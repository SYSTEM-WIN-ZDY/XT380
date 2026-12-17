# SPDX-License-Identifier: Apache-2.0
"""Production EFI/kernel refusal tests on independent GPT-bound root clones.

Run only after a full build and an immutable, full-stage hybrid image exist.
No test kernel, selector wrapper, default image or staged tree is modified.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[1]
SECTOR = 512
MIB = 1024 * 1024
ROOT_TYPE = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le
ESP_TYPE = uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le
DESCRIPTOR = "::/EFI/XJ380/root.bin"


def run(*arguments, **options):
    return subprocess.run([str(argument) for argument in arguments], check=True, **options)


def crc32c(data):
    value = 0xffffffff
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0x82f63b78 if value & 1 else 0)
    return value ^ 0xffffffff


def sha_range(path, offset=0, size=None):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        stream.seek(offset)
        remaining = path.stat().st_size - offset if size is None else size
        while remaining:
            chunk = stream.read(min(4 * MIB, remaining))
            if not chunk:
                raise AssertionError("short read while hashing " + str(path))
            digest.update(chunk)
            remaining -= len(chunk)
    return digest.hexdigest()


def gpt(path):
    with path.open("rb") as stream:
        stream.seek(SECTOR)
        header = bytearray(stream.read(SECTOR))
        if header[:8] != b"EFI PART":
            raise AssertionError("base is not GPT")
        width, checksum = struct.unpack_from("<II", header, 12)
        assert 92 <= width <= SECTOR
        header[16:20] = bytes(4)
        assert zlib.crc32(header[:width]) == checksum
        table_lba, count, stride, table_checksum = struct.unpack_from("<QIII", header, 72)
        stream.seek(table_lba * SECTOR)
        entries = stream.read(count * stride)
        assert zlib.crc32(entries) == table_checksum
    result = []
    for index in range(count):
        entry = entries[index * stride:(index + 1) * stride]
        if not any(entry[:16]):
            continue
        first, last = struct.unpack_from("<QQ", entry, 32)
        result.append({"type": entry[:16], "guid": entry[16:32], "offset": first * SECTOR,
                       "size": (last - first + 1) * SECTOR})
    return bytes(header[56:72]), result


def clone(source, destination):
    run("cp", "--reflink=auto", "--sparse=always", "--", source, destination)
    destination.chmod(0o600)


def copy_range(source, destination, offset, size):
    with source.open("rb") as incoming, destination.open("wb") as outgoing:
        incoming.seek(offset)
        remaining = size
        while remaining:
            chunk = incoming.read(min(4 * MIB, remaining))
            assert chunk
            if any(chunk):
                outgoing.write(chunk)
            else:
                outgoing.seek(len(chunk), os.SEEK_CUR)
            remaining -= len(chunk)
        outgoing.truncate(size)


def put_range(source, destination, offset):
    with source.open("rb") as incoming, destination.open("r+b") as outgoing:
        outgoing.seek(offset)
        shutil.copyfileobj(incoming, outgoing, 4 * MIB)


def marker_disk(work, kernel):
    """A genuine FAT32 marker volume which the legacy selector would accept."""
    stage = work / "legacy-stage"
    (stage / "system").mkdir(parents=True)
    shutil.copyfile(kernel, stage / "system/kernel.krl")
    (stage / "system/activept.cfk").write_bytes(b"legacy fallback must remain unreachable\n")
    partition = work / "legacy-partition.img"
    with partition.open("wb") as output:
        output.truncate(94 * MIB)
    run("mkfs.vfat", "-F", "32", "-S", "512", "-n", "XJ380LEGACY", partition,
        stdout=subprocess.DEVNULL)
    run("mcopy", "-o", "-s", "-i", partition, stage / "system", "::")
    check = run("mtype", "-i", partition, "::/system/activept.cfk", capture_output=True)
    assert b"unreachable" in check.stdout
    image = work / "legacy-marker.img"
    with image.open("wb") as output:
        output.truncate(96 * MIB)
    run("sgdisk", "--clear", "--new=1:2048:-2048", "--typecode=1:ef00", "--change-name=1:ESP", image,
        stdout=subprocess.DEVNULL)
    put_range(partition, image, MIB)
    return image


def modify_binding(image, esp, work, scenario):
    output = work / "root.bin"
    source = str(image) + "@@" + str(esp["offset"])
    run("mcopy", "-i", source, DESCRIPTOR, output)
    data = bytearray(output.read_bytes())
    assert len(data) == 96 and data[:8] == b"XJROOT01" and crc32c(data[:92]) == struct.unpack_from("<I", data, 92)[0]
    if scenario == "descriptor_crc":
        data[92] ^= 1
    else:
        offset = {"root_guid": 32, "filesystem_uuid": 64, "esp_guid": 48}[scenario]
        data[offset:offset + 16] = uuid.uuid4().bytes_le
        struct.pack_into("<I", data, 92, crc32c(data[:92]))
    output.write_bytes(data)
    run("mcopy", "-o", "-i", source, output, DESCRIPTOR)


def modify_root_kernel(image, root, work):
    partition = work / "kernel-mismatch-partition.img"
    copy_range(image, partition, root["offset"], root["size"])
    kernel = work / "different-root-kernel.krl"
    run("debugfs", "-R", f"dump /system/kernel.krl {kernel}", partition, capture_output=True)
    data = bytearray(kernel.read_bytes())
    assert len(data) > 4096
    data[len(data) // 2] ^= 0x40
    kernel.write_bytes(data)
    commands = work / "replace-kernel.commands"
    commands.write_text(f"rm /system/kernel.krl\nwrite {kernel} /system/kernel.krl\n")
    run("debugfs", "-w", "-f", commands, partition, capture_output=True)
    run("e2fsck", "-fn", partition, capture_output=True)
    readback = work / "root-kernel-readback.krl"
    run("debugfs", "-R", f"dump /system/kernel.krl {readback}", partition, capture_output=True)
    assert readback.read_bytes() == data
    put_range(partition, image, root["offset"])


def launch(work, boot, extra_disks, expected, timeout, bus, legacy_marker):
    serial = work / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "4096", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-no-shutdown",
               "-device", "ahci,id=ahci", "-drive", f"if=none,id=boot,format=raw,file={boot},cache=writeback"]
    if bus == "ahci":
        command += ["-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0"]
    else:
        command += ["-device", "nvme,drive=boot,serial=XJ380-BOUND,bootindex=0"]
    for index, disk in enumerate(extra_disks, 1):
        # OVMF may otherwise create NvVars on the first FAT disk it discovers.
        # The marker remains readable to the legacy selector; root disks stay RW.
        readonly = ",readonly=on" if disk == legacy_marker else ""
        command += ["-drive", f"if=none,id=extra{index},format=raw,file={disk},cache=writeback{readonly}"]
        if disk == legacy_marker:
            # QEMU's ide-hd rejects readonly backends; NVMe advertises them.
            command += ["-device", f"nvme,drive=extra{index},serial=XJ380-MARKER"]
        else:
            command += ["-device", f"ide-hd,bus=ahci.{index},drive=extra{index}"]
    command += ["-netdev", "user,id=net0", "-device", "e1000,netdev=net0",
                "-audiodev", "driver=none,id=snd0", "-device", "ich9-intel-hda",
                "-device", "hda-output,audiodev=snd0"]
    (work / "qemu-command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (work / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(work)), text=True)
        try:
            started = time.monotonic()
            entered = False
            while time.monotonic() - started < timeout and process.poll() is None:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                for bad in ("Page fault virtual address (cr2)", "Page Fault", "General Protection Fault",
                            "Mount bound ext4 root OK", "Mount root OK:", "Creating User Process. Process Name: login"):
                    assert bad not in content, content[-16000:]
                if expected in content:
                    # A refusal must remain terminal; do not stop at a transient warning.
                    time.sleep(1)
                    later = serial.read_text(errors="replace")
                    assert "Mount root OK:" not in later and "Mount bound ext4 root OK" not in later
                    for bad in ("Page fault virtual address (cr2)", "Page Fault", "General Protection Fault"):
                        assert bad not in later, later[-16000:]
                    return serial, expected
                if not entered and time.monotonic() - started > 10:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                time.sleep(0.2)
            raise AssertionError(f"QEMU did not reach expected refusal {expected!r}; inspect {serial}")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, required=True, help="immutable full-stage hybrid image")
    parser.add_argument("--work", type=Path, help="new artifact directory")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--bus", choices=("ahci", "nvme"), default="ahci")
    parser.add_argument("--cases", nargs="*", choices=("descriptor_crc", "esp_guid", "root_guid", "filesystem_uuid",
                                                        "root_kernel", "duplicate_disk"))
    args = parser.parse_args()
    base = args.base.resolve(strict=True)
    assert base != (ROOT / "XJ380.img").resolve(), "provide a dedicated immutable base, not the default image"
    work = args.work or Path(tempfile.mkdtemp(prefix="xj380-bound-root-qemu-"))
    work.mkdir(parents=True, exist_ok=True)
    assert not (work / "results.json").exists(), "use a fresh test work directory"
    print("Bound-root negative QEMU artifacts:", work, flush=True)
    base_digest = sha_range(base)
    disk_guid, entries = gpt(base)
    roots = [entry for entry in entries if entry["type"] == ROOT_TYPE]
    esps = [entry for entry in entries if entry["type"] == ESP_TYPE]
    assert len(roots) == len(esps) == 1
    root, esp = roots[0], esps[0]
    kernel = work / "esp-kernel.krl"
    run("mcopy", "-i", str(base) + "@@" + str(esp["offset"]), "::/system/kernel.krl", kernel)
    legacy = marker_disk(work, kernel)
    cases = args.cases or ["descriptor_crc", "esp_guid", "root_guid", "filesystem_uuid",
                          "root_kernel", "duplicate_disk"]
    results = []
    try:
        for scenario in cases:
            case = work / scenario
            case.mkdir()
            image = case / "boot.img"
            clone(base, image)
            marker = case / "legacy-marker.img"
            clone(legacy, marker)
            extra = []
            if scenario in ("descriptor_crc", "esp_guid", "root_guid", "filesystem_uuid"):
                modify_binding(image, esp, case, scenario)
            if scenario == "root_kernel":
                modify_root_kernel(image, root, case)
            protected = [(image, root["offset"], root["size"]), (marker, 0, marker.stat().st_size)]
            if scenario == "duplicate_disk":
                duplicate = case / "duplicate.img"
                clone(base, duplicate)
                extra.append(duplicate)
                protected.append((duplicate, root["offset"], root["size"]))
            extra.append(marker)
            before = [sha_range(path, offset, size) for path, offset, size in protected]
            expected = "Root binding invalid or wrong ESP. Stop." if scenario in ("descriptor_crc", "esp_guid") else \
                "Bound ext4 root refused: " + {"root_guid": "-2", "filesystem_uuid": "-117",
                                               "root_kernel": "-117", "duplicate_disk": "-76"}[scenario] + \
                " (no legacy fallback)"
            print(f"Starting {scenario} ({args.bus}); expect {expected}", flush=True)
            serial, refusal = launch(case, image, extra, expected, args.timeout, args.bus, marker)
            after = [sha_range(path, offset, size) for path, offset, size in protected]
            assert before == after, f"{scenario} changed root or legacy-marker bytes"
            record = {"case": scenario, "bus": args.bus, "refusal": refusal, "serial": str(serial),
                      "protected": [{"path": str(path), "offset": offset, "size": size,
                                     "sha256_before": first, "sha256_after": second}
                                    for (path, offset, size), first, second in zip(protected, before, after)]}
            results.append(record)
            (work / "results.json").write_text(json.dumps(results, indent=2) + "\n")
            print(f"PASS {scenario}: exact refusal; root/marker bytes unchanged", flush=True)
    finally:
        assert sha_range(base) == base_digest, "immutable base image changed"
    (work / "base.json").write_text(json.dumps({"path": str(base), "sha256": base_digest,
                                                "disk_guid": str(uuid.UUID(bytes_le=disk_guid))}, indent=2) + "\n")
    print(f"All {len(results)} production refusal cases passed; immutable base unchanged.", flush=True)


if __name__ == "__main__":
    main()
