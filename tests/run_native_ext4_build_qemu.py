# SPDX-License-Identifier: Apache-2.0
"""Native factory build through the trusted kernel/VFS API on blank GPT slices.

This is a data-volume build test, not installer whole-disk activation. It reuses
the formatter's safe disposable FAT/GPT fixtures, controller launch and ordinary
VFS persistence checks. No Ninja, default disk image, source upload or mke2fs.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import tempfile


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    sys.modules[name] = result
    spec.loader.exec_module(result)
    return result


HERE = Path(__file__).resolve().parent
base = module("native_build_format_base", HERE / "run_native_ext4_format_qemu.py")
encoder = module("native_build_package_encoder", base.ROOT / "tools/make_pak.py")
DEFAULT_BOOT = Path("/tmp/xj380-native-format-final-gui-aq5jj0pt/fat32.img")
SEED = b"native-package-seed"
ITEM = b"native-package-item"
ATTRIBUTE = bytes((index * 97 + 23) & 255 for index in range(600))
TEST_KIND = "native-ext4-factory-package-build-data-volumes"


def payload(case):
    E = encoder.Entry
    entries = [
        E(b"/", encoder.DIRECTORY, mode=0o755, seconds=1730000000),
        E(b"/dangling-import", encoder.SYMLINK, b"../unresolved", mode=0o777, seconds=1730000000),
        # Put inode data on the later pathname so /seed exercises a genuine
        # forward ordinal reference. The two installed names share one inode.
        E(b"/seed", encoder.HARDLINK, mode=0, link=b"/seed-alias"),
        E(b"/seed-alias", encoder.REGULAR, SEED, mode=0o640, uid=123, gid=456,
          seconds=10413792000, nanoseconds=123456789, xattrs=((b"user.native-package", ATTRIBUTE),)),
        E(b"/seed-cycle", encoder.SYMLINK, b"seed-cycle", mode=0o777, seconds=1730000000),
        E(b"/seed-directory", encoder.DIRECTORY, mode=0o750, uid=123, gid=456, seconds=1730000000),
        E(b"/seed-directory/item", encoder.REGULAR, ITEM, mode=0o600, uid=123, gid=456, seconds=1730000001),
        E(b"/seed-link", encoder.SYMLINK, b"seed", mode=0o777, seconds=1730000000),
    ]
    package = encoder.encode(entries)
    path = case / "native_ext4_build_payload.pak"
    path.write_bytes(package)
    header = case / "native_ext4_build_payload.inc"
    lines = ["// SPDX-License-Identifier: Apache-2.0", "// Generated test package bytes; no production hook.",
             "static const uint8_t native_build_package[] = {"]
    for start in range(0, len(package), 16):
        lines.append("    " + ", ".join(f"0x{value:02x}" for value in package[start:start + 16]) + ",")
    lines += ["};", f"static constexpr uint64_t native_build_data_bytes = {len(SEED) + len(ITEM)};", ""]
    header.write_text("\n".join(lines))
    return {"pak_sha256": base.digest(path), "payload_header_sha256": base.digest(header),
            "pak_bytes": len(package), "canonical_new_inodes": 6, "data_bytes": len(SEED) + len(ITEM)}


def link_probe(case, bus):
    binding = payload(case)
    command = base.canonical_command("out/special/main.o")
    command[command.index("-c") + 1] = str(HERE / "native_ext4_format_kernel_probe.cpp")
    command[command.index("-o") + 1] = str(case / "probe.o")
    command[command.index("-MF") + 1] = str(case / "probe.d")
    command += ["-DXJ380_FORMAT_PACKAGE=1", "-DXJ380_FORMAT_NVME=" + ("1" if bus == "nvme" else "0"),
                "-I", str(case)]
    base.run(*command, cwd=base.ROOT)
    link = base.canonical_command("out/kernel.krl")
    for suffix in ("/driver/fs/ext4/format.o", "/kernel/installer/package.o", "/kernel/installer/ext4_import.o"):
        assert any(value.endswith(suffix) for value in link), "factory package build is not ready: " + suffix
    inputs = [{"path": value, "sha256": base.digest(base.ROOT / value)}
              for value in link if value.endswith((".o", ".a"))]
    production = base.digest(base.ROOT / "out/kernel.krl")
    link[link.index("-o") + 1] = str(case / "kernel.krl")
    link += ["--wrap=_Z10mount_rootv", str(case / "probe.o")]
    base.run(*link, cwd=base.ROOT)
    (case / "build-commands.json").write_text(json.dumps({"compile": command, "link": link,
        "production_kernel_sha256": production, "production_link_inputs": inputs, **binding}, indent=2) + "\n")
    return binding


def inode(image, name):
    information = base.run("debugfs", "-R", "stat " + name, image).stdout
    match = re.search(rb"Inode:\s+(\d+)", information)
    assert match, information
    number = int(match[1])
    with image.open("rb") as stream:
        stream.seek(1024)
        superblock = stream.read(1024)
        block = 1024 << struct.unpack_from("<I", superblock, 0x18)[0]
        per_group = struct.unpack_from("<I", superblock, 0x28)[0]
        inode_size = struct.unpack_from("<H", superblock, 0x58)[0]
        descriptor_size = struct.unpack_from("<H", superblock, 0xFE)[0]
        group, local = divmod(number - 1, per_group)
        stream.seek(block + group * descriptor_size)
        descriptor = stream.read(descriptor_size)
        table = struct.unpack_from("<I", descriptor, 8)[0] | struct.unpack_from("<I", descriptor, 40)[0] << 32
        stream.seek(table * block + local * inode_size)
        raw = stream.read(inode_size)
    return number, raw


def check_import(case):
    results = []
    for index in (1, 2):
        image = case / f"partition-{index}.img"  # Extracted/checked by base.check_data first.
        assert base.run("debugfs", "-R", "cat /seed", image).stdout == SEED
        assert base.run("debugfs", "-R", "cat /seed-alias", image).stdout == SEED
        assert base.run("debugfs", "-R", "cat /seed-directory/item", image).stdout == ITEM
        number, raw = inode(image, "/seed")
        alias, alias_raw = inode(image, "/seed-alias")
        assert number == alias and raw == alias_raw
        mode = struct.unpack_from("<H", raw)[0]
        uid = struct.unpack_from("<H", raw, 2)[0] | struct.unpack_from("<H", raw, 0x78)[0] << 16
        gid = struct.unpack_from("<H", raw, 0x18)[0] | struct.unpack_from("<H", raw, 0x7A)[0] << 16
        extra = struct.unpack_from("<I", raw, 0x88)[0]
        seconds = struct.unpack_from("<i", raw, 0x10)[0] + ((extra & 3) << 32)
        assert mode == 0o100640 and uid == 123 and gid == 456
        assert struct.unpack_from("<H", raw, 0x1A)[0] == 2
        assert seconds == 10413792000 and extra >> 2 == 123456789
        attribute = case / f"partition-{index}.package-xattr"
        base.run("debugfs", "-R", f"ea_get -f {attribute} /seed user.native-package", image)
        assert attribute.read_bytes() == ATTRIBUTE
        for name, target in (("seed-link", b"seed"), ("seed-cycle", b"seed-cycle"),
                             ("dangling-import", b"../unresolved")):
            _, link = inode(image, "/" + name)
            assert struct.unpack_from("<H", link)[0] & 0o170000 == 0o120000
            assert struct.unpack_from("<I", link, 4)[0] == len(target)
            assert link[0x28:0x28 + len(target)] == target
        _, root = inode(image, "/")
        assert struct.unpack_from("<H", root)[0] == 0o40755
        assert struct.unpack_from("<H", root, 2)[0] == struct.unpack_from("<H", root, 0x18)[0] == 0
        assert inode(image, "/lost+found")[0] == 11
        results.append({"partition": index, "seed_bytes_metadata_mtime_xattr": True,
                        "hardlink_identity": True, "opaque_symlink_texts": True, "directory_item": True})
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, default=DEFAULT_BOOT)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--prepare-only", action="store_true", help="blank fixtures and PAK2 headers; no link or VM")
    parser.add_argument("--buses", nargs="+", choices=("ahci", "nvme"), default=("ahci", "nvme"))
    args = parser.parse_args()
    required = ["cp", "sgdisk", "mtype"]
    if not args.prepare_only:
        required += ["clang++", "ld", "mcopy", "qemu-system-x86_64", "e2fsck", "debugfs"]
    for tool in required:
        assert shutil.which(tool), tool + " is required"
    source = args.boot_image.resolve(strict=True)
    work = args.work.resolve() if args.work else Path(tempfile.mkdtemp(prefix="xj380-native-build-qemu-"))
    work.mkdir(parents=True, exist_ok=True)
    print("Native factory package-build QEMU workspace:", work, flush=True)
    if (work / "plan.json").exists():
        plan = json.loads((work / "plan.json").read_text())
        assert plan["source_boot"] == str(source) and plan["source_sha256"] == base.digest(source)
        assert [record["bus"] for record in plan["cases"]] == list(args.buses)
    else:
        plan = base.prepare(work, source, args.buses)
    if args.prepare_only:
        for record in plan["cases"]:
            payload(work / record["bus"])
        print("Prepared blank GUID slices and PAK2 payloads; no kernel link or VM ran.", flush=True)
        return
    results = []
    try:
        for record in plan["cases"]:
            case = work / record["bus"]
            assert not (case / "serial.log").exists(), "refusing to overwrite a previously booted case"
            for entry in record["partitions"]:
                assert base.digest(case / "data.img", entry["offset"], entry["size"]) == base.zero_digest(entry["size"])
            binding = link_probe(case, record["bus"])
            boot = case / "boot.img"
            assert not boot.samefile(source)
            boot.chmod(boot.stat().st_mode | 0o200)
            target = str(boot) + "@@1048576"
            for name, destination in ((case / "kernel.krl", "::/system/kernel.krl"),
                                      (base.ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.EFI")):
                base.run("mcopy", "-o", "-i", target, name, destination)
            for notice in ("SOURCE.json", "PROVENANCE.md"):
                name = base.ROOT / "OpenXJ380/driver/fs/ext4" / notice
                destination = "::/system/licenses/native-ext4/" + notice
                base.run("mcopy", "-o", "-i", target, name, destination)
                assert base.run("mtype", "-i", target, destination).stdout == name.read_bytes()
            result = base.launch(case, record["bus"])
            result.update(binding)
            result["partitions"] = base.check_data(case, record)
            result["imported_package"] = check_import(case)
            commands = json.loads((case / "build-commands.json").read_text())
            result["production_kernel_sha256"] = commands["production_kernel_sha256"]
            result["production_link_inputs"] = commands["production_link_inputs"]
            results.append(result)
            print(record["bus"], "native build/package/VFS/remount/Linux checks PASS", flush=True)
    finally:
        assert base.digest(source) == plan["source_sha256"], "immutable source FAT image changed"
    report = {"result": "PASS", "test_kind": TEST_KIND, "whole_disk_activation_tested": False,
              "source_boot_unchanged": True, "data_partitions_initially_zero": True,
              "mke2fs_used": False, "ninja_invoked": False,
              "probe_source_sha256": base.digest(HERE / "native_ext4_format_kernel_probe.cpp"),
              "runner_sha256": base.digest(Path(__file__)),
              "bootloader_sha256": base.digest(base.ROOT / "out/BOOTX64.efi"),
              "source_manifest_sha256": base.digest(base.ROOT / "OpenXJ380/driver/fs/ext4/SOURCE.json"),
              "provenance_sha256": base.digest(base.ROOT / "OpenXJ380/driver/fs/ext4/PROVENANCE.md"),
              "cases": results}
    (work / "results.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
