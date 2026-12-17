# SPDX-License-Identifier: Apache-2.0
"""Check production EFI/kernel staging and native GUI entry on owned clones.

Build the current product first. Supply --root-pak with the complete PAK1
installer root produced by normal image staging, including installer.elf,
/system/mod/graphics.sys, fonts and graphics resources. Minimal roots cannot
exercise the shared graphics initialization. This runner never builds, clicks
Submit, mounts a host system root, or writes a supplied input. Success cases
must publish the private root and launch the real installer through graphics;
invalid packages and roots must halt without a system-root fallback. All VMs
are stopped by the host monitor; this is not a clean guest shutdown test.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while data := stream.read(1024 * 1024):
            digest.update(data)
    return digest.hexdigest()


def run(*command):
    result = subprocess.run(list(map(str, command)), capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{command}: {result.stderr.decode(errors='replace')[-4000:]}")
    return result


def changed_sectors(before, after):
    differences = []
    with before.open("rb") as left, after.open("rb") as right:
        sector = 0
        while first := left.read(512):
            second = right.read(512)
            if first != second:
                differences.append({"sector": sector, "bytes": [
                    [index, a, b] for index, (a, b) in enumerate(zip(first, second)) if a != b]})
                if len(differences) > 256:
                    raise AssertionError("Unexpected source change exceeds the bounded audit")
            sector += 1
    return differences


def check_complete_root(path):
    """Check required regular files without extracting or following PAK paths.

    The production parser remains the authority for full package admission.
    This bounded scan only catches a minimal/wrong root before starting VMs.
    """
    required = {b"/apps/installer/installer.elf", b"/system/mod/gpu.sys", b"/system/mod/graphics.sys",
                b"/config/README.md"}
    found = set()
    total = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(16)
        if len(header) != 16 or header[:8] != b"XJPAK10\0":
            raise ValueError("--root-pak must be a complete installer PAK1 root")
        count, = struct.unpack_from("<Q", header, 8)
        if not 0 < count < 262144 or total > 8 << 30:
            raise ValueError("--root-pak is outside the PAK1 entry/byte limits")
        for _ in range(count):
            record = stream.read(16)
            if len(record) != 16:
                raise ValueError("truncated PAK1 record in --root-pak")
            length, kind, mode, size = struct.unpack("<HHIQ", record)
            if not 0 < length <= 511 or length + size > total - stream.tell():
                raise ValueError("invalid PAK1 record length in --root-pak")
            name = stream.read(length)
            if name in required:
                if name in found or kind != 1 or not size:
                    raise ValueError("required installer root path is not a unique nonempty regular file: " +
                                     repr(name))
                if name.endswith(b".elf") and not mode & 0o111:
                    raise ValueError("installer executable lacks execute mode: " + repr(name))
                found.add(name)
            stream.seek(size, 1)
        if stream.tell() != total:
            raise ValueError("trailing bytes in --root-pak")
    if required - found:
        raise ValueError("complete --root-pak required; missing " + repr(sorted(required - found)))


def entry_outcome(content, expected_package, expected_root):
    """Return true only for the expected halt or real graphics launch markers."""
    expected = expected_package if expected_package else expected_root
    failure = re.search(r"^installer: root preparation failed=(-?\d+); no system-root fallback$", content, re.M)
    native = re.search(r"^installer: native user launch result=(-?\d+)$", content, re.M)
    graphics = re.search(r"^graphics: installer launch result=(-?\d+)$", content, re.M)
    if re.search(r"^installer: graphics start failed=", content, re.M):
        raise AssertionError("Graphics initialization failed: " + content[-8000:])
    for label, match in (("root preparation", failure), ("native launch", native), ("graphics launch", graphics)):
        if match and ((label == "root preparation" and int(match[1]) != expected) or
                      (label != "root preparation" and int(match[1]) < 0)):
            raise AssertionError("Unexpected " + label + ": " + content[-8000:])
    if expected:
        complete = bool(failure)
    else:
        complete = bool(native and graphics and
                        "Creating User Process. Process Name: installer" in content and
                        re.search(r"^installer: root publication result=0 .* published=1$", content, re.M))
    if not complete:
        return False
    assert "installer: boot memory proof result=0" in content, content[-8000:]
    assert f"installer: complete package validation result={expected_package}" in content
    if expected_package == 0:
        assert "installer: retained source lifetime result=0" in content, content[-8000:]
        root_status = next(line for line in content.splitlines()
                           if line.startswith("installer: private root result="))
        assert root_status.startswith(f"installer: private root result={expected_root} "), root_status
        assert root_status.endswith("published=0"), root_status
        if expected_root:
            assert "installer: root publication result=" not in content
    else:
        assert "installer: retained source lifetime" not in content
        assert "installer: private root result=" not in content
    assert "Creating User Process. Process Name: login" not in content
    assert "Creating User Process. Process Name: shell" not in content
    assert "EXT4_VFS" not in content
    if expected:
        assert "Creating User Process. Process Name: installer" not in content
        assert native is None and graphics is None
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, required=True,
                        help="unbound FAT32 GPT boot fixture; read-only input, ESP at 1 MiB")
    parser.add_argument("--root-pak", type=Path, required=True,
                        help="complete staged installer PAK1 root with installer.elf, graphics.sys, fonts/resources")
    args = parser.parse_args()
    base = args.boot_image.resolve(strict=True)
    supplied_root = args.root_pak.resolve(strict=True)
    check_complete_root(supplied_root)
    for tool in ("qemu-system-x86_64", "mcopy", "mmd", "mdir", "mkfs.vfat", "xorriso"):
        if not shutil.which(tool):
            raise RuntimeError(tool + " is required")
    work = Path(tempfile.mkdtemp(prefix="xj380-installer-entry-qemu-"))
    print("Production installer entry fixture:", work, flush=True)
    identities = {"base": sha(base), "kernel": sha(ROOT / "out/kernel.krl"),
                  "efi": sha(ROOT / "out/BOOTX64.efi"), "root_package": sha(supplied_root)}
    system = work / "system"
    system.mkdir()
    (system / "payload").write_bytes(b"boot-owned system package\n")
    (system / "alias").hardlink_to(system / "payload")
    (system / "symlink").symlink_to("payload")
    root_pak = work / "root.pak"
    shutil.copyfile(supplied_root, root_pak)
    missing_root = work / "missing-root"
    missing_root.mkdir()
    (missing_root / "marker").write_bytes(b"structurally valid, lacks installer\n")
    missing_root_pak = work / "missing-root.pak"
    run("python3", ROOT / "tools/make_pak.py", missing_root, missing_root_pak)
    packages = {}
    for profile in ("pak1", "pak2"):
        packages[profile] = work / (profile + ".pak")
        run("python3", ROOT / "tools/make_pak.py", system, packages[profile], "--format", profile)
    bad = work / "bad-pak2.pak"
    data = bytearray(packages["pak2"].read_bytes())
    data[-1] ^= 1
    bad.write_bytes(data)
    cases = [("ahci", "pak1", packages["pak1"], root_pak, 0, 0),
             ("nvme", "pak2", packages["pak2"], root_pak, 0, 0),
             ("ahci-cd", "pak2", packages["pak2"], root_pak, 0, 0),
             ("ahci", "bad-pak2", bad, root_pak, -22, None),
             ("ahci", "missing-root-app", packages["pak2"], missing_root_pak, 0, -2)]
    results = []
    overall_success = False
    try:
        for bus, profile, package, gui_package, expected_package, expected_root in cases:
            expected = expected_package if expected_package else expected_root
            case = work / (bus + "-" + profile)
            case.mkdir()
            disk = case / "boot.img"
            if bus == "ahci-cd":
                with disk.open("wb") as stream:
                    stream.truncate(64 * 1024 * 1024)
                run("mkfs.vfat", "-F", "32", disk)
                image = str(disk)
                run("mmd", "-i", image, "::/EFI", "::/EFI/BOOT")
            else:
                run("cp", "--sparse=always", base, disk)
                disk.chmod(0o600)
                image = str(disk) + "@@1048576"
            # A bound-root fixture would take a different loader branch.
            binding = subprocess.run(["mdir", "-i", image, "::/EFI/XJ380/root.bin"], capture_output=True)
            if binding.returncode == 0:
                raise RuntimeError("Supply an unbound FAT32 boot fixture")
            directory = subprocess.run(["mdir", "-i", image, "::/installer"], capture_output=True)
            if directory.returncode:
                run("mmd", "-i", image, "::/installer")
            run("mcopy", "-o", "-i", image, ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.efi")
            run("mcopy", "-o", "-i", image, ROOT / "out/kernel.krl", "::/installer/installer-kernel.elf")
            run("mcopy", "-o", "-i", image, gui_package, "::/installer/installer-root.pak")
            run("mcopy", "-o", "-i", image, package, "::/installer/system-payload.pak")
            if bus == "ahci-cd":
                iso_root = case / "iso-root"
                (iso_root / "EFI/BOOT").mkdir(parents=True)
                embedded = iso_root / "EFI/BOOT/efiboot.img"
                disk.rename(embedded)
                disk = case / "source.iso"
                run("xorriso", "-as", "mkisofs", "-iso-level", "3", "-V", "XJ380_ENTRY",
                    "-eltorito-alt-boot", "-e", "EFI/BOOT/efiboot.img", "-no-emul-boot", "-o", disk, iso_root)
            serial = case / "serial.log"
            command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "4096", "-smp", "4",
                       "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
                       "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
                       "-drive", f"if=none,id=source,format=raw,file={disk}" +
                       (",media=cdrom,readonly=on" if bus == "ahci-cd" else "")]
            if bus in ("ahci", "ahci-cd"):
                command += ["-device", "ahci,id=sourcebus", "-device", "ide-hd,bus=sourcebus.0,drive=source,bootindex=0"]
                if bus == "ahci-cd":
                    command[-1] = "ide-cd,bus=sourcebus.0,drive=source,bootindex=0"
            else:
                command += ["-device", "nvme,drive=source,serial=XJ380-ENTRY,bootindex=0"]
            command += ["-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
                        "-audiodev", "driver=none,id=snd0", "-device", "ich9-intel-hda",
                        "-device", "hda-output,audiodev=snd0"]
            staged_digest = sha(disk)
            before = case / "staged-before-boot.img"
            run("cp", "--sparse=always", disk, before)
            before.chmod(0o400)
            started = time.monotonic()
            with (case / "qemu.log").open("w") as output:
                vm = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                      cwd=ROOT, text=True, env=dict(os.environ, TMPDIR=str(case)))
                try:
                    entered = False
                    next_progress = started + 30
                    while time.monotonic() < started + 180 and vm.poll() is None:
                        content = serial.read_text(errors="replace") if serial.exists() else ""
                        if "Page fault virtual address (cr2)" in content or "Fatal boot memory map:" in content:
                            raise AssertionError(content[-10000:])
                        if entry_outcome(content, expected_package, expected_root):
                            break
                        if not entered and time.monotonic() > started + 10:
                            vm.stdin.write("sendkey ret\n")
                            vm.stdin.flush()
                            entered = True
                        if time.monotonic() >= next_progress:
                            print(bus, profile, "waiting", round(time.monotonic() - started), flush=True)
                            next_progress += 30
                        time.sleep(0.25)
                    else:
                        raise AssertionError("expected root-halt/native-graphics-entry markers absent: " + str(serial))
                finally:
                    vm.stdin.write("quit\n") if vm.poll() is None else None
                    vm.stdin.flush() if vm.poll() is None else None
                    try:
                        vm.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        vm.kill()
                        vm.wait(timeout=5)
            final_digest = sha(disk)
            # OVMF may update metadata on a writable FAT boot volume while
            # loading files. Preserve an exact delta instead of attributing
            # all firmware activity to the kernel staging implementation.
            delta = changed_sectors(before, disk) if final_digest != staged_digest else []
            (case / "source-delta.json").write_text(json.dumps(delta, indent=2) + "\n")
            results.append({"bus": bus, "profile": profile, "expected_status": expected,
                            "expected_package_status": expected_package, "expected_private_root_status": expected_root,
                            "seconds": time.monotonic() - started, "serial_sha256": sha(serial),
                            "source_unchanged": final_digest == staged_digest,
                            "source_before_sha256": staged_digest, "source_after_sha256": final_digest,
                            "changed_sectors": len(delta),
                            "native_entry_launched": expected == 0,
                            "termination": "host-monitor-quit-after-" +
                            ("native-graphics-entry" if expected == 0 else "deliberate-kernel-stop"), "pass": True})
            print(bus, profile, "PASS", flush=True)
        assert sha(base) == identities["base"]
        assert sha(ROOT / "out/kernel.krl") == identities["kernel"]
        assert sha(ROOT / "out/BOOTX64.efi") == identities["efi"]
        assert sha(supplied_root) == identities["root_package"]
        overall_success = True
    finally:
        (work / "results.json").write_text(json.dumps({"inputs": identities, "cases": results,
            "pass": overall_success, "native_writes_submitted": False,
            "scope": "Production boot/package/source/private-root publication and graphics installer launch; "
                     "no native user installation or clean shutdown claim"},
            indent=2) + "\n")


if __name__ == "__main__":
    main()
