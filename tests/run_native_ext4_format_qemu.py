# SPDX-License-Identifier: Apache-2.0
"""Format blank GPT data partitions through the real trusted kernel/VFS API.

Requires a completed product build. Never invokes Ninja, mke2fs, or a production
image build. Source boot media/build outputs remain read only; all writes go to
disposable /tmp clones, GPT data disks, probe objects, and linked probe kernels.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
MIB = 1024 * 1024
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
DATA_TYPE = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
LAYOUT = ((1 * MIB, 129 * MIB, 5), (130 * MIB, 62 * MIB, 4))


def run(*arguments, **options):
    environment = dict(os.environ, LC_ALL="C")
    environment.update(options.pop("env", {}))
    result = subprocess.run(list(map(str, arguments)), capture_output=True, env=environment, **options)
    if result.returncode:
        raise AssertionError(f"{arguments}: {result.returncode}\n{result.stdout.decode(errors='replace')}\n"
                             f"{result.stderr.decode(errors='replace')}")
    return result


def digest(path, offset=0, length=None):
    state = hashlib.sha256()
    with Path(path).open("rb") as stream:
        stream.seek(offset)
        remaining = Path(path).stat().st_size - offset if length is None else length
        while remaining:
            chunk = stream.read(min(remaining, MIB))
            assert chunk, "unexpected short image read"
            state.update(chunk)
            remaining -= len(chunk)
    return state.hexdigest()


def zero_digest(length):
    state = hashlib.sha256()
    zero = bytes(MIB)
    while length:
        amount = min(length, len(zero))
        state.update(zero[:amount])
        length -= amount
    return state.hexdigest()


def gpt(path):
    with Path(path).open("rb") as stream:
        stream.seek(512)
        header = stream.read(512)
        assert header[:8] == b"EFI PART", "GPT source required"
        disk_guid = str(uuid.UUID(bytes_le=header[56:72]))
        entries_lba, count, size = struct.unpack_from("<QII", header, 72)
        assert count <= 4096 and 128 <= size <= 4096
        stream.seek(entries_lba * 512)
        entries = stream.read(count * size)
    partitions = []
    for index in range(count):
        entry = entries[index * size:(index + 1) * size]
        if entry[:16] == bytes(16):
            continue
        first, last = struct.unpack_from("<QQ", entry, 32)
        partitions.append({"index": index + 1, "type": str(uuid.UUID(bytes_le=entry[:16])),
                           "guid": str(uuid.UUID(bytes_le=entry[16:32])),
                           "offset": first * 512, "size": (last - first + 1) * 512})
    return disk_guid, partitions


def canonical_command(target):
    """Read canonical generated commands without executing any Ninja command."""
    text = (ROOT / "build.ninja").read_text()
    lines = re.sub(r"\$\n[ \t]*", "", text).splitlines()
    variables, rules = {}, {}
    current_rule = None
    edge = None
    for line in lines:
        if line.startswith("rule "):
            current_rule = line[5:]
        elif line and not line[0].isspace():
            current_rule = None
        if current_rule and line.startswith("  command = "):
            rules[current_rule] = line.split(" = ", 1)[1]
        assignment = re.match(r"^([A-Za-z_][A-Za-z_0-9]*) = (.*)$", line)
        if assignment:
            variables[assignment[1]] = assignment[2]
        if line.startswith("build " + target + ": "):
            rule, inputs = line.split(": ", 1)[1].split(" ", 1)
            edge = rule, inputs.split(" |", 1)[0]
    assert edge, "missing canonical target: " + target
    variables.update(out=target, **{"in": edge[1]})

    def expand(value, depth=0):
        assert depth < 32, "recursive Ninja variable"
        value = value.replace("$$", "\x00")
        value = re.sub(r"\$(?:\{([A-Za-z_][A-Za-z_0-9]*)\}|([A-Za-z_][A-Za-z_0-9]*))",
                       lambda match: expand(variables[match[1] or match[2]], depth + 1), value)
        return value.replace("\x00", "$")

    command = expand(rules[edge[0]]).rsplit(" && ", 1)[-1]
    assert "$" not in command, "unsupported shell expansion in canonical command"
    return shlex.split(command)


def link_probe(case, bus):
    command = canonical_command("out/special/main.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/native_ext4_format_kernel_probe.cpp")
    command[command.index("-o") + 1] = str(case / "probe.o")
    command[command.index("-MF") + 1] = str(case / "probe.d")
    command.append("-DXJ380_FORMAT_NVME=" + ("1" if bus == "nvme" else "0"))
    run(*command, cwd=ROOT)
    link = canonical_command("out/kernel.krl")
    assert any(value.endswith("/driver/fs/ext4/format.o") for value in link), "formatter build is not ready"
    link[link.index("-o") + 1] = str(case / "kernel.krl")
    link.extend(("--wrap=_Z10mount_rootv", str(case / "probe.o")))
    run(*link, cwd=ROOT)
    (case / "build-commands.json").write_text(json.dumps({"compile": command, "link": link}, indent=2) + "\n")


def validate_boot_source(source):
    _, partitions = gpt(source)
    assert len(partitions) == 1 and partitions[0]["index"] == 1, "single-partition FAT boot image required"
    assert partitions[0]["type"] == str(ESP_TYPE) and partitions[0]["offset"] == MIB
    with source.open("rb") as stream:
        stream.seek(MIB + 0x52)
        assert stream.read(8) == b"FAT32   ", "FAT32 boot source required"
    image = str(source) + "@@1048576"
    run("mtype", "-i", image, "::/system/activept.cfk")
    for name in ("::/EFI/XJ380/root.bin", "::/installer/installer-kernel.elf"):
        result = subprocess.run(["mtype", "-i", image, name], capture_output=True)
        assert result.returncode, "bound/installer boot source is not suitable: " + name


def prepare(work, source, buses):
    validate_boot_source(source)
    plan = {"source_boot": str(source), "source_sha256": digest(source), "cases": []}
    for bus in buses:
        case = work / bus
        case.mkdir()
        boot = case / "boot.img"
        run("cp", "--sparse=always", "--", source, boot)
        disk = case / "data.img"
        with disk.open("wb") as stream:
            stream.truncate(196 * MIB)
        disk_guid = str(uuid.uuid4())
        arguments = ["sgdisk", "--clear", "--disk-guid=" + disk_guid]
        for index, (offset, size, _) in enumerate(LAYOUT, 1):
            first, last = offset // 512, (offset + size) // 512 - 1
            arguments.extend((f"--new={index}:{first}:{last}", f"--typecode={index}:8300",
                              f"--partition-guid={index}:" + str(uuid.uuid4()),
                              f"--change-name={index}:native-format-{index}"))
        run(*arguments, disk)
        actual_guid, entries = gpt(disk)
        assert actual_guid == disk_guid and len(entries) == 2
        for entry, (offset, size, _) in zip(entries, LAYOUT):
            assert entry["type"] == str(DATA_TYPE) and (entry["offset"], entry["size"]) == (offset, size)
            assert digest(disk, offset, size) == zero_digest(size), "data partition was not initially blank"
        record = {"bus": bus, "data_disk_guid": disk_guid, "partitions": entries,
                  "initial_gpt_prefix_sha256": digest(disk, 0, MIB),
                  "initial_gpt_suffix_sha256": digest(disk, disk.stat().st_size - MIB, MIB)}
        (case / "fixture.json").write_text(json.dumps(record, indent=2) + "\n")
        plan["cases"].append(record)
    (work / "plan.json").write_text(json.dumps(plan, indent=2) + "\n")
    return plan


def launch(case, bus):
    serial = case / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", "max", "-m", "2048",
               "-smp", "4", "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-nic", "none",
               "-drive", f"if=none,id=boot,format=raw,file={case / 'boot.img'},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=data,format=raw,file={case / 'data.img'},cache=writeback"]
    if bus == "ahci":
        command += ["-device", "ide-hd,bus=ahci.1,drive=data"]
    else:
        command += ["-device", "nvme,drive=data,serial=XJ380-NATIVE-FORMAT"]
    (case / "qemu-command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (case / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(case)))
        started, entered = time.monotonic(), False
        try:
            while process.poll() is None and time.monotonic() - started < 240:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-16000:]
                assert "NATIVE_EXT4_FORMAT FAIL" not in content, content[-16000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.1)
            assert process.poll() == 0, "formatter worker did not power off cleanly: " + str(serial)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    content = serial.read_text(errors="replace")
    assert "NATIVE_EXT4_FORMAT DONE PASS" in content, content[-16000:]
    assert "failures=0" in content and "EXT4: power cleanup complete (0)" in content, content[-16000:]
    return {"bus": bus, "checks": content.count("NATIVE_EXT4_FORMAT PASS"),
            "guest_poweroff_returncode": process.returncode, "serial": str(serial),
            "probe_kernel_sha256": digest(case / "kernel.krl"),
            "data_image_sha256": digest(case / "data.img")}


def copy_partition(source, destination, offset, size):
    with source.open("rb") as input_stream, destination.open("wb") as output:
        input_stream.seek(offset)
        while size:
            data = input_stream.read(min(size, MIB))
            assert data
            output.write(data)
            size -= len(data)


def check_data(case, record):
    disk = case / "data.img"
    disk_guid, entries = gpt(disk)
    assert disk_guid == record["data_disk_guid"] and entries == record["partitions"]
    assert digest(disk, 0, MIB) == record["initial_gpt_prefix_sha256"]
    assert digest(disk, disk.stat().st_size - MIB, MIB) == record["initial_gpt_suffix_sha256"]
    expected = bytearray(20000)
    expected[37:37 + len(b"native-format-persist")] = b"native-format-persist"
    results = []
    for index, entry in enumerate(entries):
        image = case / f"partition-{index + 1}.img"
        copy_partition(disk, image, entry["offset"], entry["size"])
        fsck = run("e2fsck", "-fn", image)
        (case / f"partition-{index + 1}.fsck.log").write_bytes(fsck.stdout + fsck.stderr)
        assert run("debugfs", "-R", "cat /format-result", image).stdout == expected
        info = run("debugfs", "-R", "stat /format-result", image).stdout
        assert b"Mode:  0600" in info and b"User:   123" in info and b"Group:   456" in info, info
        removed = run("debugfs", "-R", "stat /removed", image)
        assert b"File not found" in removed.stderr, removed.stdout
        value = case / f"partition-{index + 1}.xattr"
        run("debugfs", "-R", f"ea_get -f {value} /format-result user.native-format", image)
        assert value.read_bytes() == bytes((i * 73 + 11) % 256 for i in range(600))
        journal = run("debugfs", "-R", "stat <8>", image).stdout
        assert re.search(rb"Size:\s*" + str(LAYOUT[index][2] * MIB).encode() + rb"\b", journal), journal
        with image.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
        wanted_uuid = bytearray(range(0x20, 0x30))
        wanted_uuid[0] = 0x4e if record["bus"] == "nvme" else 0x41
        wanted_uuid[1] = index + 1
        assert superblock[0x68:0x78] == wanted_uuid
        assert struct.unpack_from("<I", superblock, 0x60)[0] == 0x2c2, "RECOVER or unexpected feature remains"
        assert struct.unpack_from("<I", superblock, 0xe8)[0] == 0, "orphan remains after clean unmount"
        results.append({"partition": index + 1, "size": entry["size"], "journal_mib": LAYOUT[index][2],
                        "filesystem_uuid": str(uuid.UUID(bytes=bytes(wanted_uuid))), "linux_fsck": True,
                        "exact_data_xattr_metadata": True, "recover": False, "orphan": 0})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, required=True, help="read-only single-ESP FAT32 source image")
    parser.add_argument("--work", type=Path, help="reuse a prepared, unbooted workspace")
    parser.add_argument("--prepare-only", action="store_true", help="make blank fixtures; do not compile/link/boot")
    parser.add_argument("--buses", nargs="+", choices=("ahci", "nvme"), default=("ahci", "nvme"))
    args = parser.parse_args()
    required = ["cp", "sgdisk", "mtype"]
    if not args.prepare_only:
        required += ["clang++", "ld", "mcopy", "qemu-system-x86_64", "e2fsck", "debugfs"]
    for tool in required:
        assert shutil.which(tool), tool + " is required"
    source = args.boot_image.resolve(strict=True)
    work = args.work.resolve() if args.work else Path(tempfile.mkdtemp(prefix="xj380-native-format-qemu-"))
    work.mkdir(parents=True, exist_ok=True)
    print("Native formatter QEMU workspace:", work, flush=True)
    if (work / "plan.json").exists():
        plan = json.loads((work / "plan.json").read_text())
        assert plan["source_boot"] == str(source) and plan["source_sha256"] == digest(source)
        assert [entry["bus"] for entry in plan["cases"]] == list(args.buses)
    else:
        plan = prepare(work, source, args.buses)
    if args.prepare_only:
        print("Prepared blank GUID data partitions; no VM, kernel link or image format ran.", flush=True)
        return
    results = []
    try:
        for record in plan["cases"]:
            case = work / record["bus"]
            assert not (case / "serial.log").exists(), "refusing to overwrite an already booted test case"
            for entry in record["partitions"]:
                assert digest(case / "data.img", entry["offset"], entry["size"]) == zero_digest(entry["size"])
            link_probe(case, record["bus"])
            boot_clone = case / "boot.img"
            assert not boot_clone.samefile(source), "boot staging must use an independent clone"
            boot_clone.chmod(boot_clone.stat().st_mode | 0o200)
            image = str(case / "boot.img") + "@@1048576"
            run("mcopy", "-o", "-i", image, work / record["bus"] / "kernel.krl", "::/system/kernel.krl")
            run("mcopy", "-o", "-i", image, ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.EFI")
            for notice in ("SOURCE.json", "PROVENANCE.md"):
                source_notice = ROOT / "OpenXJ380/driver/fs/ext4" / notice
                destination = "::/system/licenses/native-ext4/" + notice
                run("mcopy", "-o", "-i", image, source_notice, destination)
                assert run("mtype", "-i", image, destination).stdout == source_notice.read_bytes()
            result = launch(case, record["bus"])
            result["partitions"] = check_data(case, record)
            results.append(result)
            print(record["bus"], "real kernel format/VFS, busy-range refusal, remount and Linux fsck PASS", flush=True)
    finally:
        assert digest(source) == plan["source_sha256"], "source boot image changed"
    (work / "results.json").write_text(json.dumps({"result": "PASS", "source_boot_unchanged": True,
        "data_partitions_initially_zero": True, "mke2fs_used": False, "ninja_invoked": False,
        "probe_source_sha256": digest(ROOT / "tests/native_ext4_format_kernel_probe.cpp"),
        "bootloader_sha256": digest(ROOT / "out/BOOTX64.efi"),
        "source_manifest_sha256": digest(ROOT / "OpenXJ380/driver/fs/ext4/SOURCE.json"),
        "provenance_sha256": digest(ROOT / "OpenXJ380/driver/fs/ext4/PROVENANCE.md"),
        "cases": results}, indent=2) + "\n")


if __name__ == "__main__":
    main()
