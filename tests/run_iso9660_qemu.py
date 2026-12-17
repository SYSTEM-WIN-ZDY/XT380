# SPDX-License-Identifier: Apache-2.0
"""Test the real VFS driver on disposable IDE and AHCI optical media.

The production kernel/image are read-only inputs. A separate probe kernel is
linked, injected into a boot-image copy, and exercised against read-only ISOs.
"""
import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time

from run_native_ext4_qemu import ROOT, ninja_command, run
from run_ntfs_qemu import boot_kernel


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def fixtures(work):
    path = ROOT / "OpenXJ380/tests/test_iso9660.py"
    spec = importlib.util.spec_from_file_location("iso_fixture", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    result = []
    for name, joliet in (("plain", False), ("joliet", True), ("malformed", False)):
        data, offsets, _ = module.fixture(joliet=joliet)
        if name == "malformed":
            data[offsets[0]] = 1
        image = work / (name + ".iso")
        image.write_bytes(data)
        result.append(image)
    files = work / "rock-ridge-files"
    files.mkdir()
    name = "Mixed-中文-" + "long-name-" * 18 + ".txt"
    payload = files / name
    payload.write_bytes(bytes((i * 79 + 17) % 256 for i in range(12000)))
    payload.chmod(0o640)
    os.link(payload, files / "hard-link")
    os.utime(payload, (1700000001, 1700000002))
    (files / "relative-link").symlink_to(name)
    (files / "absolute-link").symlink_to("/mnt/iso-local/" + name)
    (files / "directory-link").symlink_to("level-0")
    (files / "cycle-a").symlink_to("cycle-b")
    (files / "cycle-b").symlink_to("cycle-a")
    os.mkfifo(files / "named-pipe", 0o644)
    shutil.copy2(result[0], files / "inner.iso")
    deep = files
    for index in range(12):
        deep /= f"level-{index}"
    deep.mkdir(parents=True)
    (deep / "inside.txt").write_bytes(b"deep directory\n")
    image = work / "rr.iso"
    run("xorriso", "-hardlinks", "on", "-as", "mkisofs", "-quiet", "-R", "-J", "-iso-level", "3",
        "-rr_reloc_dir", ".rr_moved", "-uid", "123", "-gid", "456", "-o", image, files,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    result.append(image)
    return result


def root_extent(image):
    with image.open("rb") as source:
        source.seek(512)
        header = source.read(512)
        assert header[:8] == b"EFI PART"
        source.seek(struct.unpack_from("<Q", header, 72)[0] * 512)
        table = source.read(128 * 128)
    for offset in range(0, len(table), 128):
        if table[offset:offset + 16].hex() == "af3dc60f838472478e793d69d8477de4":
            first, last = struct.unpack_from("<QQ", table, offset + 32)
            return first * 512, (last - first + 1) * 512
    raise AssertionError("userspace probe needs a disposable ext4 boot image")


def extract_root(image, path):
    start, length = root_extent(image)
    with image.open("rb") as source, path.open("wb") as output:
        source.seek(start)
        while length:
            chunk = source.read(min(length, 4 * 1024 * 1024))
            assert chunk
            if any(chunk):
                output.write(chunk)
            else:
                output.seek(len(chunk), 1)
            length -= len(chunk)
        output.truncate()
    return start


def install_guest(image, work, media):
    run("clang++", "-O2", "-std=c++17", "-ffreestanding", "-fno-builtin", "-fno-pie", "-fno-stack-protector",
        "-fno-exceptions", "-fno-rtti", "-mno-red-zone", "-nostdinc", "-I", ROOT / "user/xapi/include",
        "-I", ROOT / "include", "-Wall", "-Wextra", "-Werror", "-c", ROOT / "tests/iso9660_mount_guest.cpp",
        "-o", work / "guest.o")
    run("ld", "-Ttext=0x400000", "-e", "_start", "--build-id=none", "-z", "noexecstack",
        work / "guest.o", "-o", work / "guest.elf")
    root = work / "guest-root.img"
    start = extract_root(image, root)
    files = {"/apps/iso9660-test/" + path.name: path for path in media}
    files["/apps/system/login/login.elf"] = work / "guest.elf"
    files["/apps/system/mountiso/mountiso.elf"] = ROOT / "out/mountiso.elf"
    files["/system/mod/gpu.sys"] = ROOT / "out/gpu.sys"
    files["/system/mod/graphics.sys"] = ROOT / "out/graphics.sys"
    commands = ["mkdir /apps/iso9660-test", "mkdir /apps/system/mountiso", "symlink /apps/iso9660-test/alias.iso rr.iso"]
    for destination, source in files.items():
        commands += ["rm " + destination, "write " + str(source) + " " + destination]
    for command in commands:
        run("debugfs", "-w", "-R", command, root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for destination, source in files.items():
        actual = subprocess.check_output(["debugfs", "-R", "cat " + destination, str(root)], stderr=subprocess.DEVNULL)
        assert actual == source.read_bytes(), destination
    with (work / "fsck-before.log").open("w") as log:
        run("e2fsck", "-fn", root, stdout=log, stderr=subprocess.STDOUT)
    with image.open("r+b") as output, root.open("rb") as source:
        output.seek(start)
        shutil.copyfileobj(source, output, 4 * 1024 * 1024)
    root.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--transport", choices=("ahci", "ide", "both"), default="both")
    options = parser.parse_args()
    for name in ("qemu-system-x86_64", "mcopy", "debugfs", "e2fsck", "xorriso", "clang++"):
        if not shutil.which(name):
            raise SystemExit("missing separate host tool: " + name)
    work = Path(tempfile.mkdtemp(prefix="xj380-iso9660-qemu-"))
    print("ISO9660 QEMU artifacts:", work, flush=True)
    with (work / "build.log").open("w") as log:
        run(ROOT / "ninja", "-f", "build.ninja", "out/kernel.krl", "out/mountiso.elf", "out/graphics.sys", "-j8", cwd=ROOT,
            stdout=log, stderr=subprocess.STDOUT)
    compile_command = ninja_command("out/special/main.o")
    for flag, value in (("-c", ROOT / "tests/iso9660_kernel_probe.cpp"),
                        ("-o", work / "probe.o"), ("-MF", work / "probe.d")):
        compile_command[compile_command.index(flag) + 1] = str(value)
    run(*compile_command, cwd=ROOT)
    link_command = ninja_command("out/kernel.krl")
    link_command[link_command.index("-o") + 1] = str(work / "kernel.krl")
    run(*link_command, "--wrap=_Z10mount_rootv", "--wrap=_Z9vfs_writeP8vfs_nodePvmm", work / "probe.o", cwd=ROOT)
    boot = work / "boot.img"
    run("cp", "--reflink=auto", "--sparse=always", options.boot_image, boot)
    boot_kernel(boot, work, work / "kernel.krl")
    media = fixtures(work)
    install_guest(boot, work, media)
    original = [sha(image) for image in media]
    transports = ("ahci", "ide") if options.transport == "both" else (options.transport,)
    for transport in transports:
        serial = work / (transport + "-serial.log")
        command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max",
                   "-m", "4096", "-smp", "4", "-bios", str(ROOT / "OVMF.fd"), "-display", "none",
                   "-monitor", "stdio", "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
                   "-drive", f"if=none,id=boot,format=raw,file={boot}", "-device", "ahci,id=ahci",
                   "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
                   "-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
                   "-audiodev", "driver=none,id=snd0", "-device", "ich9-intel-hda",
                   "-device", "hda-output,audiodev=snd0"]
        if transport == "ide":
            command += ["-device", "piix3-ide,id=legacyide"]
        for index, image in enumerate(media):
            bus = f"ahci.{index + 1}" if transport == "ahci" else f"legacyide.{index // 2},unit={index % 2}"
            command += ["-drive", f"if=none,id=optical{index},format=raw,media=cdrom,readonly=on,file={image}",
                        "-device", f"ide-cd,bus={bus},drive=optical{index}"]
        with (work / (transport + "-qemu.log")).open("w") as log:
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=log, stderr=log,
                                       cwd=ROOT, env={**os.environ, "TMPDIR": str(work)}, text=True)
            try:
                started = time.monotonic()
                entered = False
                while time.monotonic() - started < 240 and process.poll() is None:
                    content = serial.read_text(errors="replace") if serial.exists() else ""
                    if any(marker in content for marker in ("ISO9660_TEST FAIL", "ISO9660_TEST DONE FAIL",
                           "ISO9660_USER FAIL", "ISO9660_USER DONE FAIL", "Page fault virtual address (cr2)",
                           "Kernel Panic", "ROOT_KERNEL_MISMATCH", "ROOT_BINDING_INVALID")):
                        raise AssertionError(content[-18000:])
                    if "ISO9660_TEST DONE PASS" in content and "ISO9660_USER DONE PASS" in content:
                        print(transport + ": " + "\n".join(line for line in content.splitlines()
                                                           if "ISO9660_TEST" in line or "ISO9660_USER" in line), flush=True)
                        break
                    if not entered and time.monotonic() - started > 10:
                        process.stdin.write("sendkey ret\n")
                        process.stdin.flush()
                        entered = True
                    time.sleep(0.1)
                else:
                    raise AssertionError("ISO9660 probe did not complete: " + str(serial) + "\n" +
                                         (work / (transport + "-qemu.log")).read_text(errors="replace")[-2000:])
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        assert [sha(image) for image in media] == original, "read-only source media changed"
        root = work / "checked-root.img"
        extract_root(boot, root)
        for path in media:
            actual = subprocess.check_output(["debugfs", "-R", "cat /apps/iso9660-test/" + path.name, str(root)],
                                             stderr=subprocess.DEVNULL)
            assert hashlib.sha256(actual).hexdigest() == sha(path), "local ISO bytes changed: " + path.name
        root.unlink()
    print("ISO9660 QEMU PASS: optical + local files, Rock Ridge, user mount/unmount, source references, zero ISO writes", flush=True)


if __name__ == "__main__":
    main()
