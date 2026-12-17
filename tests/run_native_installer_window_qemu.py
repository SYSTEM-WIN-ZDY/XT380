# SPDX-License-Identifier: Apache-2.0
"""Exercise the real trusted whole-disk factory coordinator on disposable media.

Requires a completed current product build. No Ninja or production installer
boot route is invoked. An optional cold boot is a separate host-quit smoke test;
the factory guests must power off normally. Every image write stays under /tmp.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent


def module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    sys.modules[name] = result
    spec.loader.exec_module(result)
    return result


base = module("installer_window_format_base", HERE / "run_native_ext4_format_qemu.py")
encoder = module("installer_window_package", base.ROOT / "tools/make_pak.py")
images = module("installer_window_images", base.ROOT / "OpenXJ380/tools/make_disk_image.py")
staging = module("installer_window_staging", base.ROOT / "tools/ninja_build.py")
MIB = 1048576
TARGET_BYTES = 768 * MIB
DEFAULT_BOOT = Path("/tmp/xj380-factory-gui-nrwx0pbc/fat32-base.img")


def payload_record(entry):
    return {"path_hex": entry.path.hex(), "kind": entry.kind, "mode": entry.mode,
            "uid": entry.uid, "gid": entry.gid, "seconds": entry.seconds, "nanoseconds": entry.nanoseconds,
            "bytes": len(entry.payload), "sha256": hashlib.sha256(entry.payload).hexdigest(),
            "target_hex": entry.payload.hex() if entry.kind == encoder.SYMLINK else None,
            "link_hex": entry.link.hex(), "xattrs": [(name.hex(), value.hex()) for name, value in entry.xattrs]}


def ready_inputs():
    command = base.canonical_command("out/kernel.krl")
    required = ("/kernel/installer/factory.o", "/kernel/installer/disk_layout.o",
                "/kernel/installer/esp_verify.o", "/kernel/installer/ext4_verify.o",
                "/driver/block_access.o", "/driver/fs/ext4/ext4.o", "/driver/fs/fatfs/fatfs.o",
                "/driver/fs/fatfs/diskio.o", "/driver/fs/fatfs/ffsystem.o")
    inputs = [value for value in command if value.endswith((".o", ".a"))]
    for suffix in required:
        assert any(value.endswith(suffix) for value in inputs), "new production build is not ready: " + suffix
    kernel = base.ROOT / "out/kernel.krl"
    for value in inputs:
        path = base.ROOT / value
        assert path.is_file(), "missing production link input: " + value
        assert kernel.stat().st_mtime_ns >= path.stat().st_mtime_ns, "production kernel predates " + value
        if any(value.endswith(suffix) for suffix in required):
            relative = value[4:] if value.startswith("out/") else value.replace("/out/", "/", 1)
            source = (base.ROOT / relative).with_suffix(".cpp")
            assert path.stat().st_mtime_ns >= source.stat().st_mtime_ns, "stale factory object: " + value
    return {"kernel_sha256": base.digest(kernel), "efi_sha256": base.digest(base.ROOT / "out/BOOTX64.efi"),
            "link_inputs": [{"path": value, "sha256": base.digest(base.ROOT / value)} for value in inputs]}


def add_diagnostics(stage):
    # Explicit test-only additions to an owned current staging tree. No host
    # symlinks are ever followed during independent target verification.
    directory = stage / "__factory_fixture"
    directory.mkdir(mode=0o750)
    data = bytes((i * 61 + 13) & 255 for i in range(12003))
    canonical = directory / "data"
    canonical.write_bytes(data)
    canonical.chmod(0o640)
    os.setxattr(canonical, "user.factory", bytes((i * 97 + 23) & 255 for i in range(600)))
    os.utime(canonical, ns=(10413792000123456789, 10413792000123456789))
    (directory / "hard-alias").hardlink_to(canonical)
    (directory / "dangling").symlink_to("../missing-factory-target")
    (directory / "self").symlink_to("self")
    (directory / "long-link").symlink_to("../" + "q" * 300)
    for count in (59, 60, 61):
        (directory / f"boundary-{count}").symlink_to("r" * count)
    os.setxattr(directory, "user.factory.dir", b"directory\0metadata")


def prepare(work, source, profile, buses):
    production = ready_inputs()
    base.validate_boot_source(source)
    assert source.stat().st_size == 512 * MIB and not (source.stat().st_mode & 0o222)
    stage = work / "stage"
    assert not stage.exists(), "refusing to overwrite a staging tree"
    if profile == "full":
        staging.stage_full_system(stage, include_linux_compat=False, filesystem="ext4")
    else:
        for name in ("EFI/BOOT", "system", "config"):
            (stage / name).mkdir(parents=True, exist_ok=True)
        for original, target in ((base.ROOT / "out/BOOTX64.efi", "EFI/BOOT/BOOTX64.EFI"),
                                 (base.ROOT / "out/kernel.krl", "system/kernel.krl"),
                                 (base.ROOT / "docs/CONFIG.md", "config/README.md")):
            shutil.copy2(original, stage / target)
    add_diagnostics(stage)
    entries = encoder.collect(stage, package_format="pak2")
    manifest = [payload_record(entry) for entry in entries]
    package = encoder.encode(entries)
    assert 64 <= len(package) <= 256 * MIB, "fixture exceeds the disposable boot-volume budget"
    pak = work / "factory.pak"
    pak.write_bytes(package)
    manifest_path = work / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")
    assert base.digest(stage / "system/kernel.krl") == production["kernel_sha256"]
    assert base.digest(stage / "EFI/BOOT/BOOTX64.EFI") == production["efi_sha256"]
    assert [payload_record(entry) for entry in encoder.collect(stage, package_format="pak2")] == manifest
    plan = {"source_boot": str(source), "source_sha256": base.digest(source), "profile": profile,
            "production": production, "pak_sha256": base.digest(pak), "pak_bytes": len(package),
            "manifest_sha256": base.digest(manifest_path), "records": len(entries),
            "regular_data_bytes": sum(len(e.payload) for e in entries if e.kind == encoder.REGULAR),
            "diagnostic_extensions": True, "cases": []}
    header_crc, body_crc = struct.unpack_from("<I", package, 60)[0], struct.unpack_from("<I", package, 56)[0]
    for bus in buses:
        case = work / bus
        case.mkdir()
        base.run("cp", "--sparse=always", "--", source, case / "boot.img")
        target = case / "data.img"
        with target.open("xb") as stream:
            stream.truncate(TARGET_BYTES)
        assert base.digest(target) == base.zero_digest(TARGET_BYTES)
        (case / "native_installer_payload.inc").write_text(
            "// SPDX-License-Identifier: Apache-2.0\n"
            f"static constexpr uint64_t NativeInstallerPackageBytes = {len(package)}ULL;\n"
            f"static constexpr uint32_t NativeInstallerBodyCrc = 0x{body_crc:08x}U;\n"
            f"static constexpr uint32_t NativeInstallerHeaderCrc = 0x{header_crc:08x}U;\n")
        plan["cases"].append({"bus": bus, "target_initially_zero": True, "target_bytes": TARGET_BYTES})
    (work / "plan.json").write_text(json.dumps(plan, indent=2) + "\n")
    return plan


def link_and_stage(case, bus, work, plan):
    compile_command = base.canonical_command("out/special/main.o")
    compile_command[compile_command.index("-c") + 1] = str(HERE / "native_installer_window_kernel_probe.cpp")
    compile_command[compile_command.index("-o") + 1] = str(case / "probe.o")
    compile_command[compile_command.index("-MF") + 1] = str(case / "probe.d")
    compile_command += ["-DXJ380_INSTALLER_NVME=" + ("1" if bus == "nvme" else "0"), "-I", str(case)]
    base.run(*compile_command, cwd=base.ROOT)
    link = base.canonical_command("out/kernel.krl")
    assert ready_inputs() == plan["production"], "frozen production inputs changed"
    link[link.index("-o") + 1] = str(case / "kernel.krl")
    link += ["--wrap=_Z10mount_rootv", str(case / "probe.o")]
    base.run(*link, cwd=base.ROOT)
    (case / "commands.json").write_text(json.dumps({"compile": compile_command, "link": link}, indent=2) + "\n")
    boot = case / "boot.img"
    boot.chmod(boot.stat().st_mode | 0o200)
    image = str(boot) + "@@1048576"
    for original, target in ((case / "kernel.krl", "::/system/kernel.krl"),
                             (base.ROOT / "out/BOOTX64.efi", "::/EFI/BOOT/BOOTX64.EFI"),
                             (work / "factory.pak", "::/__factory.payload.pak")):
        base.run("mcopy", "-o", "-i", image, original, target)
    transported = base.run("mtype", "-i", image, "::/__factory.payload.pak").stdout
    assert hashlib.sha256(transported).hexdigest() == plan["pak_sha256"]
    for notice in ("SOURCE.json", "PROVENANCE.md"):
        original = base.ROOT / "OpenXJ380/driver/fs/ext4" / notice
        base.run("mcopy", "-o", "-i", image, original, "::/system/licenses/native-ext4/" + notice)


def launch(case, bus, timeout):
    serial = case / "serial.log"
    assert not serial.exists(), "a previously attempted VM case is never automatically restarted"
    command = ["qemu-system-x86_64", "-machine", "q35", "-accel", "tcg", "-cpu", "max", "-m", "2048",
               "-smp", "4", "-bios", str(base.ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio",
               "-serial", "file:" + str(serial), "-no-reboot", "-nic", "none",
               "-drive", f"if=none,id=boot,format=raw,file={case / 'boot.img'},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=boot,bootindex=0",
               "-drive", f"if=none,id=data,format=raw,file={case / 'data.img'},cache=writeback"]
    command += ["-device", "ide-hd,bus=ahci.1,drive=data"] if bus == "ahci" else [
        "-device", "nvme,drive=data,serial=XJ380-NATIVE-INSTALLER"]
    (case / "qemu-command.json").write_text(json.dumps(command, indent=2) + "\n")
    with (case / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output,
                                   text=True, cwd=base.ROOT, env=dict(os.environ, TMPDIR=str(case)))
        (case / "qemu.pid").write_text(str(process.pid) + "\n")
        started, entered, last_report = time.monotonic(), False, 0
        try:
            while process.poll() is None and time.monotonic() - started < timeout:
                elapsed = time.monotonic() - started
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-16000:]
                assert "NATIVE_INSTALLER_WINDOW FAIL" not in content, content[-16000:]
                if not entered and elapsed > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if elapsed - last_report >= 30:
                    phases = [line for line in content.splitlines() if "FACTORY" in line or
                              "NATIVE_INSTALLER_WINDOW" in line]
                    print(bus, "live pid", process.pid, "elapsed", round(elapsed, 1),
                          phases[-1] if phases else "waiting for worker", flush=True)
                    last_report = elapsed
                time.sleep(0.15)
            assert process.poll() == 0, "factory guest did not power off within deadline: " + str(serial)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
                (case / "forced-stop.json").write_text(json.dumps({"failure_cleanup": True,
                    "pid": process.pid, "returncode": process.returncode}) + "\n")
    content = serial.read_text(errors="replace")
    assert "NATIVE_INSTALLER_WINDOW DONE PASS" in content and "failures=0" in content, content[-16000:]
    assert "EXT4: power cleanup complete (0)" in content, content[-16000:]
    return {"bus": bus, "checks": content.count("NATIVE_INSTALLER_WINDOW PASS"),
            "runtime_seconds": time.monotonic() - started, "guest_poweroff_returncode": process.returncode,
            "monitor_quit_used": False, "serial": str(serial), "serial_sha256": base.digest(serial),
            "probe_kernel_sha256": base.digest(case / "kernel.krl"),
            "data_image_sha256": base.digest(case / "data.img")}


def sparse_partition(source, destination, offset, count):
    with source.open("rb") as incoming, destination.open("xb") as outgoing:
        outgoing.truncate(count)
        incoming.seek(offset)
        while count:
            data = incoming.read(min(4 * MIB, count))
            assert data
            if data.count(0) == len(data):
                outgoing.seek(len(data), os.SEEK_CUR)
            else:
                outgoing.write(data)
            count -= len(data)


def identities(bus):
    prefix = 0x4E if bus == "nvme" else 0x41
    values = [bytearray(range(start, start + 16)) for start in (0x10, 0x30, 0x50, 0x70)]
    for index, value in enumerate(values):
        value[0] = prefix + index
    return {"disk": uuid.UUID(bytes_le=bytes(values[0])), "root": uuid.UUID(bytes_le=bytes(values[1])),
            "esp": uuid.UUID(bytes_le=bytes(values[2])), "filesystem": uuid.UUID(bytes=bytes(values[3]))}


def debugfs(image, command):
    return base.run("debugfs", "-R", command, image).stdout


def verify_tree(image, manifest, case):
    with image.open("rb") as stream:
        stream.seek(1024)
        superblock = stream.read(1024)
        block_bytes = 1024 << struct.unpack_from("<I", superblock, 24)[0]
        per_group = struct.unpack_from("<I", superblock, 40)[0]
        inode_bytes = struct.unpack_from("<H", superblock, 88)[0]
        descriptor_bytes = struct.unpack_from("<H", superblock, 254)[0]
    assert block_bytes == 4096 and inode_bytes == 256 and descriptor_bytes == 64

    def inode(number):
        group, local = divmod(number - 1, per_group)
        with image.open("rb") as stream:
            stream.seek(block_bytes + group * descriptor_bytes)
            descriptor = stream.read(descriptor_bytes)
            table = struct.unpack_from("<I", descriptor, 8)[0] | struct.unpack_from("<I", descriptor, 40)[0] << 32
            stream.seek(table * block_bytes + local * inode_bytes)
            data = stream.read(inode_bytes)
        assert len(data) == inode_bytes
        return data

    def children(number):
        result = {}
        for line in debugfs(image, f"ls -p <{number}>").splitlines():
            if not line.strip():
                continue
            fields = line.split(b"/")
            assert len(fields) >= 7 and fields[0] == b"", line
            name, child = fields[5], int(fields[1])
            assert name not in result and child > 0, line
            result[name] = child
        return result

    expected = {bytes.fromhex(entry["path_hex"]): entry for entry in manifest}
    numbers, directories, verified_inodes = {b"/": 2}, {}, set()
    expected_children = {path: set() for path, entry in expected.items() if entry["kind"] == encoder.DIRECTORY}
    references = {path: 1 for path, entry in expected.items() if entry["kind"] != encoder.HARDLINK}
    for path, entry in expected.items():
        if path != b"/":
            parent, name = path.rsplit(b"/", 1)
            expected_children[parent or b"/"].add(name)
        if entry["kind"] == encoder.HARDLINK:
            references[bytes.fromhex(entry["link_hex"])] += 1
    for path in sorted(expected):
        entry = expected[path]
        if path != b"/":
            parent, name = path.rsplit(b"/", 1)
            numbers[path] = directories[parent or b"/"][name]
        number = numbers[path]
        canonical_path = bytes.fromhex(entry["link_hex"]) if entry["kind"] == encoder.HARDLINK else path
        canonical = expected[canonical_path]
        raw = inode(number)
        kind = canonical["kind"]
        mode = {encoder.REGULAR: 0o100000, encoder.DIRECTORY: 0o40000, encoder.SYMLINK: 0o120000}[kind]
        assert struct.unpack_from("<H", raw)[0] == mode | canonical["mode"], path
        uid = struct.unpack_from("<H", raw, 2)[0] | struct.unpack_from("<H", raw, 120)[0] << 16
        gid = struct.unpack_from("<H", raw, 24)[0] | struct.unpack_from("<H", raw, 122)[0] << 16
        extra = struct.unpack_from("<I", raw, 136)[0]
        seconds = struct.unpack_from("<i", raw, 16)[0] + ((extra & 3) << 32)
        assert (uid, gid, seconds, extra >> 2) == (canonical["uid"], canonical["gid"],
                canonical["seconds"], canonical["nanoseconds"]), path
        if kind == encoder.DIRECTORY:
            entries = children(number)
            assert entries.pop(b".") == number
            parent = path.rsplit(b"/", 1)[0] or b"/"
            assert entries.pop(b"..") == numbers[parent]
            allowed = expected_children[path].copy()
            if path == b"/" and b"/lost+found" not in expected:
                allowed.add(b"lost+found")
                assert entries[b"lost+found"] == 11
                assert children(11) == {b".": 11, b"..": 2}
                factory = inode(11)
                assert struct.unpack_from("<H", factory)[0] == 0o40700
                assert struct.unpack_from("<H", factory, 2)[0] == 0
                assert struct.unpack_from("<H", factory, 24)[0] == 0
            assert set(entries) == allowed, (path, set(entries), allowed)
            directories[path] = entries
        else:
            size = struct.unpack_from("<I", raw, 4)[0] | struct.unpack_from("<I", raw, 108)[0] << 32
            assert size == canonical["bytes"], path
            assert struct.unpack_from("<H", raw, 26)[0] == references[canonical_path], path
        if number in verified_inodes:
            assert numbers.get(canonical_path, number) == number
            continue
        verified_inodes.add(number)
        if kind == encoder.REGULAR:
            output = case / (f"inode-{number}.bin")
            debugfs(image, f"dump <{number}> {output}")
            assert output.stat().st_size == canonical["bytes"] and base.digest(output) == canonical["sha256"], path
        elif kind == encoder.SYMLINK:
            size = canonical["bytes"]
            # Native fresh writer uses <60 bytes for its inline form; this is
            # not a general classifier for arbitrary imported ext4 media.
            if size < 60:
                target = raw[40:40 + size]
            else:
                header = raw[40:100]
                assert struct.unpack_from("<H", header)[0] == 0xF30A
                assert struct.unpack_from("<H", header, 2)[0] == 1 and struct.unpack_from("<H", header, 6)[0] == 0
                logical, length, high, low = struct.unpack_from("<IHHI", header, 12)
                assert logical == 0 and length == 1 and size <= 4095
                with image.open("rb") as stream:
                    stream.seek((low | high << 32) * block_bytes)
                    target = stream.read(size)
            assert target.hex() == canonical["target_hex"], path
        attributes = {}
        for line in debugfs(image, f"ea_list <{number}>").splitlines():
            match = re.match(rb"\s+(.+?) \([0-9]+\)", line)
            if match:
                attributes[match[1]] = None
        wanted = {bytes.fromhex(name): bytes.fromhex(value) for name, value in canonical["xattrs"]}
        assert set(attributes) == set(wanted), (path, set(attributes), set(wanted))
        for index, (name, value) in enumerate(wanted.items()):
            assert re.fullmatch(rb"user\.[A-Za-z0-9_.-]+", name), "fixture EA name needs explicit quoting support"
            output = case / f"inode-{number}-ea-{index}.bin"
            debugfs(image, f"ea_get -f {output} <{number}> {name.decode('ascii')}")
            assert output.read_bytes() == value, (path, name)
    for path, entry in expected.items():
        if entry["kind"] == encoder.HARDLINK:
            assert numbers[path] == numbers[bytes.fromhex(entry["link_hex"])]
    return {"records": len(expected), "canonical_inodes_verified": len(verified_inodes),
            "exact_namespace_content_mode_owner_mtime_links_xattrs": True,
            "permitted_extra": "empty factory lost+found inode11 only"}


def check_disk(case, bus, work, plan):
    disk = case / "data.img"
    expected = identities(bus)
    layout = images.partition_layout("ext4", 768, 64)
    images.verify_gpt(disk, layout, expected)
    verification = base.run("sgdisk", "-v", disk)
    assert b"No problems found" in verification.stdout
    (case / "gpt-check.log").write_bytes(verification.stdout + verification.stderr)
    root, esp = case / "root.img", case / "esp.img"
    for output, (_, first, last, _) in zip((root, esp), layout):
        sparse_partition(disk, output, first * 512, (last - first + 1) * 512)
    for program, image in (("e2fsck", root), ("fsck.fat", esp)):
        result = base.run(program, "-fn" if program == "e2fsck" else "-n", image)
        (case / (program + ".log")).write_bytes(result.stdout + result.stderr)
    with root.open("rb") as stream:
        stream.seek(1024)
        superblock = stream.read(1024)
    assert not (struct.unpack_from("<I", superblock, 96)[0] & 4)
    assert struct.unpack_from("<I", superblock, 232)[0] == 0
    assert uuid.UUID(bytes=superblock[104:120]) == expected["filesystem"]
    tree = verify_tree(root, json.loads((work / "manifest.json").read_text()), case)
    binding_bytes = base.run("mtype", "-i", esp, "::/EFI/XJ380/root.bin").stdout
    binding = images.parse_root_binding(binding_bytes)
    assert binding["disk_guid"] == expected["disk"] and binding["root_guid"] == expected["root"]
    assert binding["esp_guid"] == expected["esp"] and binding["filesystem_uuid"] == expected["filesystem"]
    kernel = base.run("mtype", "-i", esp, "::/system/kernel.krl").stdout
    loader = base.run("mtype", "-i", esp, "::/EFI/BOOT/BOOTX64.EFI").stdout
    assert hashlib.sha256(kernel).hexdigest() == plan["production"]["kernel_sha256"]
    assert hashlib.sha256(loader).hexdigest() == plan["production"]["efi_sha256"]
    assert (binding["kernel_size"], binding["kernel_crc32c"]) == (len(kernel), encoder.crc32c(kernel))
    absent = subprocess.run(["mtype", "-i", str(esp), "::/system/activept.cfk"], capture_output=True)
    assert absent.returncode, "minimal ESP must not enable legacy-root fallback"
    (case / "binding.bin").write_bytes(binding_bytes)
    return {"gpt_independent_check": True, "root_fsck_exit": 0, "esp_fsck_exit": 0,
            "recover": False, "orphan": 0, "tree": tree,
            "binding_kernel_efi_exact": True, "no_legacy_marker_in_esp": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--boot-image", type=Path, default=DEFAULT_BOOT)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--profile", choices=("smoke", "full"), default="full")
    parser.add_argument("--buses", nargs="+", choices=("ahci", "nvme"), default=("ahci", "nvme"))
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--boot-smoke", action="store_true", help="separate production cold boot; stopped by host quit")
    args = parser.parse_args()
    assert args.timeout >= 60 and (not args.boot_smoke or args.profile == "full")
    work = args.work.resolve() if args.work else Path(tempfile.mkdtemp(prefix="xj380-native-installer-qemu-"))
    assert work.is_relative_to(Path("/tmp")) and work != Path("/tmp")
    assert re.fullmatch(r"/tmp/[A-Za-z0-9_./-]+", str(work)), "debugfs output paths require a simple /tmp directory"
    work.mkdir(parents=True, exist_ok=True)
    assert work.stat().st_uid == os.getuid(), "workspace must be owned by the current user"
    source = args.boot_image.resolve(strict=True)
    print("Native trusted factory QEMU workspace:", work, flush=True)
    if (work / "plan.json").exists():
        plan = json.loads((work / "plan.json").read_text())
        assert plan["profile"] == args.profile and [record["bus"] for record in plan["cases"]] == args.buses
        assert plan["source_boot"] == str(source) and plan["source_sha256"] == base.digest(source)
        assert plan["production"] == ready_inputs() and plan["pak_sha256"] == base.digest(work / "factory.pak")
        assert plan["manifest_sha256"] == base.digest(work / "manifest.json")
    else:
        plan = prepare(work, source, args.profile, args.buses)
    if args.prepare_only:
        print("Prepared current package, owned source clones and all-zero targets; no link or VM ran.", flush=True)
        return
    results = []
    try:
        for record in plan["cases"]:
            case, bus = work / record["bus"], record["bus"]
            assert not (case / "serial.log").exists(), "refusing automatic restart of an attempted case"
            assert base.digest(case / "data.img") == base.zero_digest(TARGET_BYTES)
            link_and_stage(case, bus, work, plan)
            result = launch(case, bus, args.timeout)
            result["offline"] = check_disk(case, bus, work, plan)
            if args.boot_smoke:
                sys.path.insert(0, str(HERE))
                smoke = module("installer_window_cold_smoke", HERE / "run_bound_root_smoke_qemu.py")
                cold = case / "cold-boot"
                cold.mkdir()
                result["production_boot_smoke"] = smoke.boot(case / "data.img", "login", bus, cold)
                assert base.digest(case / "data.img") == result["data_image_sha256"]
            (case / "results.json").write_text(json.dumps(result, indent=2) + "\n")
            results.append(result)
            print(bus, "trusted native factory/Linux readback PASS", flush=True)
    finally:
        assert base.digest(source) == plan["source_sha256"], "read-only source template changed"
        assert ready_inputs() == plan["production"], "production build outputs changed"
    report = {"result": "PASS",
              "scope": "Trusted production native whole-disk factory coordinator, not enabled installer UI",
              "profile": args.profile, "production": plan["production"], "pak_sha256": plan["pak_sha256"],
              "manifest_sha256": plan["manifest_sha256"], "source_boot_unchanged": True,
              "default_image_written": False, "ninja_invoked": False, "mke2fs_or_mkfs_host_used": False,
              "single_vm_at_a_time": True, "diagnostic_extensions_to_staged_payload": True,
              "probe_source_sha256": base.digest(HERE / "native_installer_window_kernel_probe.cpp"),
              "runner_sha256": base.digest(Path(__file__)), "cases": results}
    (work / "results.json").write_text(json.dumps(report, indent=2) + "\n")


if __name__ == "__main__":
    main()
