#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise production EFI -> private installer root -> native GUI -> real worker.

No build, probe kernel, Ready override, host ext4 formatter, or host mount is
used. Inputs are only read; writes are confined to a fresh owned /tmp or /var/tmp directory.
Example (after building and packaging the current product separately)::

  python3 tests/run_installer_native_qemu.py prepare --work /tmp/native-install-1 \
      --root-pak /tmp/installer-root.pak --system-pak /tmp/system-payload.pak
  python3 tests/run_installer_native_qemu.py run --work /tmp/native-install-1 --bus ahci

Use --action english/target/next/submit/wait-success/poweroff for individual
steps when a foreground supervisor owns the VM, or click --x X --y Y after
inspecting a screenshot. `run` retains the initiating parent throughout launch,
ordinary input, shutdown and verification; sandboxed sessions may kill detached
VMs when their initiating command exits. `all` also prepares the inputs and
executes each requested bus sequentially. A failed/attempted case is never
automatically restarted. `stop` is failure cleanup, never a guest-shutdown pass.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))
MIB = 1024 * 1024
TARGET_BYTES = 768 * MIB


def imported(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    result = importlib.util.module_from_spec(spec)
    sys.modules[name] = result
    spec.loader.exec_module(result)
    return result


# Importing this module only defines helpers. Its probe/link/launch functions
# are deliberately never called by this production runner.
checks = imported("installer_native_offline_checks", HERE / "run_native_installer_window_qemu.py")
encoder, images = checks.encoder, checks.images


def sha(path):
    return checks.base.digest(path)


def run(*command, **options):
    return checks.base.run(*command, **options)


def export_fat32_tree(image, destination):
    # The generic oracle uses C locale for diagnostic parsing. mtools also
    # uses that locale for filenames, which would replace valid Unicode LFNs.
    run("mcopy", "-s", "-i", image, "::*", destination, env={"LC_ALL": "C.UTF-8"})


def save(path, value):
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, indent=2) + "\n")
    temporary.replace(path)


def owned_work(value):
    work = Path(value).resolve()
    roots = (Path("/tmp"), Path("/var/tmp"), ROOT / "out")
    assert any(work != root and work.is_relative_to(root) for root in roots), \
        "writes require an owned temporary-directory or repository out child"
    assert re.fullmatch(r"/[A-Za-z0-9_./-]+", str(work)), \
        "simple paths are required by debugfs/HMP"
    work.mkdir(parents=True, exist_ok=True)
    assert work.stat().st_uid == os.getuid()
    return work


def required(*programs):
    for program in programs:
        assert shutil.which(program), program + " is required"


def decode_package(path, legacy=False):
    """Build a readback manifest without extracting or following package paths.

    Re-encoding must reproduce every byte, checking lengths, CRCs, metadata,
    identities and reserved fields against the existing first-party encoder.
    The production boot importer remains the authority for actual admission.
    """
    data = path.read_bytes()
    entries, identities = [], {}
    if legacy:
        assert len(data) >= 16 and data[:8] == encoder.LEGACY_MAGIC, "--root-pak must be PAK1"
        count, = struct.unpack_from("<Q", data, 8)
        offset = 16
        assert count < encoder.MAX_ENTRIES
        for _ in range(count):
            assert offset + 16 <= len(data)
            length, kind, mode, size = struct.unpack_from("<HHIQ", data, offset)
            offset += 16
            assert length + size <= len(data) - offset
            name = data[offset:offset + length]
            offset += length
            entries.append(encoder.Entry(name, kind, data[offset:offset + size], mode))
            offset += size
        assert offset == len(data) and encoder.encode_legacy(entries) == data
    else:
        assert len(data) >= 64 and data[:8] == encoder.MAGIC, "--system-pak must be PAK2"
        count, = struct.unpack_from("<Q", data, 24)
        assert count <= encoder.MAX_ENTRIES
        offset, aliases = 64, []
        for _ in range(count):
            assert offset + 64 <= len(data)
            size, length, kind, attr_count, identity, payload_bytes, mode, uid, gid, nsec, sec, attr_bytes, reserved = \
                struct.unpack_from("<QIHHQQIIIIqII", data, offset)
            assert not reserved and size == 64 + length + payload_bytes + attr_bytes
            assert size <= len(data) - offset
            at = offset + 64
            name, payload = data[at:at + length], data[at + length:at + length + payload_bytes]
            at += length + payload_bytes
            end, attributes = at + attr_bytes, []
            for _ in range(attr_count):
                assert at + 8 <= end
                name_bytes, zero, value_bytes = struct.unpack_from("<HHI", data, at)
                at += 8
                assert not zero and name_bytes + value_bytes <= end - at
                attributes.append((data[at:at + name_bytes], data[at + name_bytes:at + name_bytes + value_bytes]))
                at += name_bytes + value_bytes
            assert at == end
            entry = encoder.Entry(name, kind, payload, mode, uid, gid, sec, nsec, tuple(attributes))
            entries.append(entry)
            if kind == encoder.HARDLINK:
                aliases.append((entry, identity))
            else:
                assert identity == len(entries) and identity not in identities
                identities[identity] = name
            offset += size
        for entry, identity in aliases:
            entry.link = identities[identity]
        assert offset == len(data) and encoder.encode(entries) == data
    return entries


def legacy_manifest(path):
    """Hash PAK1 data in bounded chunks, without several full archive copies.

    The guest's actual package validator remains the admission authority.
    This independent host decoder supplies the complete offline readback list.
    """
    result, names = [], {}
    with path.open("rb") as stream:
        header = stream.read(16)
        assert len(header) == 16 and header[:8] == encoder.LEGACY_MAGIC
        count, = struct.unpack_from("<Q", header, 8)
        assert count <= encoder.MAX_ENTRIES
        for _ in range(count):
            header = stream.read(16)
            assert len(header) == 16
            length, kind, mode, size = struct.unpack("<HHIQ", header)
            name = stream.read(length)
            assert 0 < length <= 511 and len(name) == length and name.startswith(b"/") and b"\0" not in name
            assert name not in names and kind in (encoder.REGULAR, encoder.DIRECTORY)
            assert size <= 0xffffffff and (kind != encoder.DIRECTORY or not size)
            assert all(part and part not in (b".", b"..") for part in name.split(b"/")[1:])
            name.decode("utf-8")
            digest, remaining = hashlib.sha256(), size
            while remaining:
                data = stream.read(min(1024 * 1024, remaining))
                assert data
                digest.update(data)
                remaining -= len(data)
            names[name] = kind
            result.append({"path_hex": name.hex(), "kind": kind, "mode": mode,
                           "uid": 0, "gid": 0, "seconds": 0, "nanoseconds": 0,
                           "bytes": size, "sha256": digest.hexdigest(), "target_hex": None,
                           "link_hex": "", "xattrs": []})
        assert not stream.read(1), "trailing PAK1 bytes"
    for name in names:
        parent = name.rsplit(b"/", 1)[0] or b"/"
        assert parent == b"/" or names.get(parent) == encoder.DIRECTORY
    return result


def input_proof(path):
    path = path.resolve(strict=True)
    assert path.is_file()
    return {"path": str(path), "bytes": path.stat().st_size, "sha256": sha(path)}


def unchanged(plan, full=True):
    for record in plan["inputs"].values():
        path = Path(record["path"])
        assert path.is_file() and path.stat().st_size == record["bytes"] and (not full or sha(path) == record["sha256"]), \
            "read-only input changed: " + str(path)
    for record in plan["cases"]:
        path = Path(record["source_iso"])
        assert path.is_file() and (not full or sha(path) == record["source_iso_sha256"]), "read-only source ISO changed"


def load(work, full=True):
    plan = json.loads((work / "plan.json").read_text())
    assert plan["version"] == 1 and plan["work"] == str(work)
    # Inputs remain frozen while a human may refine interaction coordinates.
    # Keep preparation and execution runner identities distinct in the report.
    plan["execution_runner_sha256"] = sha(Path(__file__))
    assert sha(work / "manifest.json") == plan["manifest_sha256"]
    unchanged(plan, full=full)
    return plan


def case_for(work, plan, bus):
    record = next(item for item in plan["cases"] if item["bus"] == bus)
    case = work / bus
    assert case.is_dir() and Path(record["source_iso"]) == case / "source.iso"
    return case, record


def cpu_model(accel, model):
    if accel == "kvm":
        return "host"
    if accel != "tcg":
        raise ValueError("unsupported installer accelerator")
    return model


def prepare(args, work):
    accel = getattr(args, "accel", "tcg")
    model = cpu_model(accel, getattr(args, "cpu", "max"))
    required("mkfs.vfat", "mmd", "mcopy", "mtype", "xorriso")
    assert not (work / "plan.json").exists(), "refusing to overwrite a prepared run"
    assert len(set(args.buses)) == len(args.buses)
    inputs = {"root_pak": input_proof(args.root_pak), "system_pak": input_proof(args.system_pak),
              "kernel": input_proof(getattr(args, "kernel", None) or ROOT / "out/kernel.krl"),
              "efi": input_proof(getattr(args, "efi", None) or ROOT / "out/BOOTX64.efi"),
              "bios": input_proof(args.bios)}
    root_entries = decode_package(Path(inputs["root_pak"]["path"]), legacy=True)
    root_paths = {entry.path for entry in root_entries}
    assert {b"/apps/installer/installer.elf", b"/config/README.md"} <= root_paths, "complete installer root required"
    filesystem = getattr(args, "filesystem", "ext4")
    selected = Path(inputs["system_pak"]["path"])
    streaming = False
    with selected.open("rb") as stream:
        header = stream.read(64)
        streaming = header[:8] in (encoder.MAGIC, b"XJDUAL01")
        if header[:8] == b"XJDUAL01":
            streaming = True
            _, version, offset, ext4_bytes, fat_offset, fat_bytes = struct.unpack("<8sQQQQQ16x", header)
            assert version == 1 and offset == 64 and fat_offset == 64 + ext4_bytes
            assert fat_offset + fat_bytes == selected.stat().st_size
            offset, remaining = (64, ext4_bytes) if filesystem == "ext4" else (fat_offset, fat_bytes)
            selected = work / "selected-system.pak"
            stream.seek(offset)
            with selected.open("xb") as output:
                while remaining:
                    data = stream.read(min(1024 * 1024, remaining))
                    assert data
                    output.write(data)
                    remaining -= len(data)
    manifest = legacy_manifest(selected) if filesystem == "fat32" else [
        checks.payload_record(entry) for entry in decode_package(selected)]
    if streaming and filesystem == "fat32":
        manifest.insert(0, checks.payload_record(encoder.Entry(b"/", encoder.DIRECTORY, mode=0o755)))
    paths = {bytes.fromhex(entry["path_hex"]): entry for entry in manifest}
    assert {b"/apps", b"/system", b"/config/README.md"} <= set(paths), "full system package required"
    loader_path = b"/system/boot/BOOTX64.EFI" if filesystem == "fat32" else b"/EFI/BOOT/BOOTX64.EFI"
    if filesystem == "fat32":
        assert b"/EFI/BOOT/BOOTX64.EFI" not in paths, "the ESP must be the only default EFI entry"
    partitioned = filesystem == "ext4" and loader_path not in paths and b"/system/kernel.krl" not in paths
    if partitioned:
        boot_root = Path(getattr(args, "boot_root", None) or ROOT / "out/installer-boot")
        for name, key in (("kernel.krl", "kernel"), ("BOOTX64.EFI", "efi")):
            proof = input_proof(boot_root / "EFI/XJ380" / name)
            assert proof["sha256"] == inputs[key]["sha256"], "independent boot files must match the production build"
            inputs["boot_" + key] = proof
    else:
        for name, key in ((b"/system/kernel.krl", "kernel"), (loader_path, "efi")):
            assert name in paths and paths[name]["kind"] == encoder.REGULAR
            assert paths[name]["sha256"] == inputs[key]["sha256"], \
                "system package must contain the unchanged current production " + key
    save(work / "manifest.json", manifest)
    plan = {"version": 1, "work": str(work), "runner_sha256": sha(Path(__file__)), "inputs": inputs,
            "manifest_sha256": sha(work / "manifest.json"), "records": len(manifest),
            "package_data_bytes": sum(entry["bytes"] for entry in manifest if entry["kind"] == encoder.REGULAR),
            "production_kernel_unmodified": True, "ready_override": False, "probe_kernel": False,
            "target_bytes": getattr(args, "target_mib", 768) * MIB, "filesystem": filesystem,
            "memory_mib": getattr(args, "memory_mib", 2048),
            "accel": accel, "cpu": model,
            "virtio_rng": bool(getattr(args, "virtio_rng", False)),
            "streaming_source": streaming, "partitioned": partitioned,
            "source_transport": getattr(args, "source_transport", "optical"),
            "keyboard_control": getattr(args, "keyboard", False), "cases": []}
    budget = sum(inputs[key]["bytes"] for key in ("kernel", "efi", "root_pak", "system_pak"))
    if partitioned:
        budget += inputs["boot_kernel"]["bytes"] + inputs["boot_efi"]["bytes"]
    automatic_mib = max(64, ((budget + 16 * MIB + 16 * MIB - 1) // (16 * MIB)) * 16)
    esp_mib = args.esp_mib or automatic_mib
    assert 64 <= esp_mib <= 4096 and esp_mib % 16 == 0, "boot FAT must be 64..4096 MiB in 16 MiB units"
    assert budget + 8 * MIB < esp_mib * MIB, "increase --esp-mib to fit both complete packages"
    plan["esp_mib"] = esp_mib
    source_iso = getattr(args, "source_iso", None)
    if source_iso is None:
        iso_tree = work / "iso-root"
        (iso_tree / "EFI/BOOT").mkdir(parents=True)
        boot = iso_tree / "EFI/BOOT/efiboot.img"
        with boot.open("xb") as stream:
            stream.truncate(esp_mib * MIB)
        run("mkfs.vfat", "-F", "32", boot)
        run("mmd", "-i", boot, "::/EFI", "::/EFI/BOOT", "::/installer")
        destinations = {"efi": "::/EFI/BOOT/BOOTX64.EFI", "kernel": "::/installer/installer-kernel.elf",
                        "root_pak": "::/installer/installer-root.pak", "system_pak": "::/installer/system-payload.pak"}
        for key, destination in destinations.items():
            run("mcopy", "-i", boot, inputs[key]["path"], destination)
            assert hashlib.sha256(run("mtype", "-i", boot, destination).stdout).hexdigest() == inputs[key]["sha256"]
        if partitioned:
            run("mmd", "-i", boot, "::installer/boot-files", "::installer/boot-files/EFI", "::installer/boot-files/EFI/XJ380")
            for key, name in (("boot_efi", "BOOTX64.EFI"), ("boot_kernel", "kernel.krl")):
                run("mcopy", "-i", boot, inputs[key]["path"], "::installer/boot-files/EFI/XJ380/" + name)
        if streaming:
            metadata, catalog = work / "system-index.metadata", work / "system-index.pak"
            index_tool = ROOT / "tools/make_installer_stream_index.py"
            run(sys.executable, index_tool, "prepare", "--source", inputs["system_pak"]["path"], "--output", metadata)
            run(sys.executable, index_tool, "bind", "--source", metadata, "--image", boot, "--output", catalog,
                *(["--boot-files"] if partitioned else []))
            run("mcopy", "-i", boot, catalog, "::/installer/system-index.pak")
    for bus in args.buses:
        case = work / bus
        case.mkdir()
        if partitioned:
            shutil.copyfile(inputs["bios"]["path"], case / "firmware.fd")
        iso = case / "source.iso"
        if source_iso is not None:
            if plan["source_transport"] == "optical":
                iso.symlink_to(source_iso.resolve())
            elif plan["source_transport"] == "usb-iso":
                from installer_usb_media import make_fat32_usb
                make_fat32_usb(source_iso, iso, getattr(args, "usb_mib", 8192))
            else:
                shutil.copyfile(source_iso, iso)
                with iso.open("r+b") as stream:
                    stream.truncate(max(iso.stat().st_size, getattr(args, "usb_mib", 8192) * MIB))
        else:
            run("xorriso", "-as", "mkisofs", "-iso-level", "3", "-V", "XJ380_NATIVE_INSTALLER",
                "-eltorito-alt-boot", "-e", "EFI/BOOT/efiboot.img", "-no-emul-boot",
                "-efi-boot-part", "--efi-boot-image", "-o", iso, iso_tree)
            iso.chmod(0o444 if plan["source_transport"] == "optical" else 0o600)
        target = case / "data.img"
        with target.open("xb") as stream:
            stream.truncate(plan["target_bytes"])
        assert sha(target) == checks.base.zero_digest(plan["target_bytes"])
        plan["cases"].append({"bus": bus, "source_iso": str(iso), "source_iso_sha256": sha(iso),
                              "target_initially_zero": True, "target_initial_sha256": sha(target)})
    save(work / "plan.json", plan)
    unchanged(plan)
    return plan


def qemu_command(case, plan, bus):
    # Version 1 plans written before accelerator selection always used TCG.
    accel = plan.get("accel", "tcg")
    model = cpu_model(accel, plan.get("cpu", "max"))
    cpu = [] if model == "default" else ["-cpu", model]
    firmware = (["-drive", f"if=pflash,format=raw,file={case / 'firmware.fd'}"] if plan.get("partitioned") else
                ["-bios", plan["inputs"]["bios"]["path"]])
    rng = ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0"] if plan.get("virtio_rng") else []
    if plan.get("boot_installed"):
        target_device = ("nvme,drive=target,serial=XJ380-NATIVE-GUI" if plan.get("installed_bus") == "nvme" else
                         "ide-hd,bus=installbus.0,drive=target")
        return ["qemu-system-x86_64", "-machine", "q35", "-accel", accel, *cpu, *rng,
                "-m", str(plan.get("memory_mib", 2048)), "-smp", "4",
                *firmware, "-display", "none", "-vga", "std", "-nic", "none",
                "-monitor", "none", "-qmp", "stdio", "-serial", "file:" + str(case / "serial.log"),
                "-no-reboot", "-device", "ahci,id=installbus",
                "-drive", f"if=none,id=target,format=raw,cache=writeback,file={case / 'data.img'}",
                "-device", target_device +
                ("" if plan.get("boot_entry_only") else ",bootindex=0")]
    transport = plan.get("source_transport", "optical")
    if transport == "optical":
        source = ["-drive", f"if=none,id=source,format=raw,media=cdrom,readonly=on,file={case / 'source.iso'}",
                  "-device", "ide-cd,bus=installbus.0,drive=source,bootindex=0"]
    else:
        source = ["-drive", f"if=none,id=source,format=raw,cache=writeback,readonly=off,file={case / 'source.iso'}",
                  "-device", "qemu-xhci,id=sourceusb" + (",p2=8,p3=0" if transport != "usb" else "")]
        if transport == "usb-hub":
            source += ["-device", "usb-hub,id=sourcehub,bus=sourceusb.0,port=1"]
        port = "1.2" if transport == "usb-hub" else "1"
        source += ["-device", f"usb-storage,id=installer-source,bus=sourceusb.0,port={port},drive=source,bootindex=0"]
    extra = []
    if plan.get("partition_fixture") and plan.get("esp_disk"):
        extra = ["-drive", f"if=none,id=sharedesp,format=raw,cache=writeback,file={case / 'esp-disk.img'}",
                 "-device", "ide-hd,bus=installbus.2,drive=sharedesp"]
    return ["qemu-system-x86_64", "-machine", "q35", "-accel", accel, *cpu, *rng,
            "-m", str(plan.get("memory_mib", 2048)), "-smp", "4",
            *firmware, "-display", "none", "-vga", "std", "-nic", "none",
            "-monitor", "none", "-qmp", "stdio", "-serial", "file:" + str(case / "serial.log"),
            "-no-reboot", "-device", "ahci,id=installbus",
            *source,
            "-drive", f"if=none,id=target,format=raw,cache=writeback,file={case / 'data.img'}",
            "-device", "ide-hd,bus=installbus.1,drive=target" if bus == "ahci" else
            "nvme,drive=target,serial=XJ380-NATIVE-GUI", *extra]


def mailbox(case):
    directory = case / "mailbox"
    for name in ("requests", "sent", "responses"):
        (directory / name).mkdir(parents=True, exist_ok=True)
    return directory


def send_qmp(process, message):
    data = memoryview(json.dumps(message).encode("utf-8") + b"\r\n")
    while data:
        written = process.stdin.write(data)
        assert written, "QMP stdin closed"
        data = data[written:]
    process.stdin.flush()


def dispatch_mailbox(directory, process, inflight):
    # One supervisor exclusively owns QMP stdin/stdout. Frontends publish a
    # complete request by rename, and never interleave protocol bytes or consume
    # each other's events/responses. Retain sent requests for the audit trail.
    # One outstanding command prevents a large HMP reply from filling stdout
    # while the publisher is blocked filling stdin with later requests.
    if inflight:
        return
    for request in sorted((directory / "requests").glob("*.json"))[:1]:
        identity = request.stem
        assert re.fullmatch(r"[0-9a-f]{32}", identity), "invalid mailbox request identity"
        assert not request.is_symlink() and request.stat().st_size <= 16384
        value = json.loads(request.read_text())
        assert value.get("id") == identity and value.get("execute") == "human-monitor-command"
        assert isinstance(value.get("arguments", {}).get("command-line"), str)
        assert identity not in inflight and not (directory / "responses" / request.name).exists()
        inflight.add(identity)
        send_qmp(process, value)
        request.rename(directory / "sent" / request.name)


def qmp_response(directory, identity, line):
    destination = directory / "responses" / (identity + ".json")
    temporary = destination.with_suffix(".tmp")
    temporary.write_bytes(line + b"\n")
    temporary.replace(destination)


def supervise(work, bus):
    """Own QEMU's stdio QMP, file mailbox, events and actual child exit code."""
    # Preparation and the final audit hash every input byte. The supervisor
    # must reach QMP promptly instead of rehashing several GiB before launch.
    plan = load(work, full=False)
    case, record = case_for(work, plan, bus)
    command = qemu_command(case, plan, bus)
    save(case / "qemu-command.json", command)
    directory = mailbox(case)
    process, events, failure, forced, inflight = None, [], None, False, set()

    def terminate(_signum, _frame):
        nonlocal forced
        forced = True
        if process and process.poll() is None:
            process.terminate()

    signal.signal(signal.SIGTERM, terminate)
    signal.signal(signal.SIGINT, terminate)
    started = time.time()
    with (case / "qemu.log").open("x") as output, (case / "qmp-events.jsonl").open("x") as event_log:
        try:
            process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=output,
                                       bufsize=0, cwd=ROOT, env={**os.environ, "TMPDIR": str(case)})
            save(case / "qemu-process.json", {"pid": process.pid, "supervisor_pid": os.getpid(), "started": started})
            deadline = time.monotonic() + 30
            buffer, capabilities, admitted = b"", False, False
            while process.poll() is None or select.select([process.stdout], [], [], 0)[0]:
                if admitted and process.poll() is None:
                    dispatch_mailbox(directory, process, inflight)
                assert admitted or time.monotonic() < deadline, "QMP capability negotiation timed out"
                if not select.select([process.stdout], [], [], 0.05)[0]:
                    continue
                chunk = os.read(process.stdout.fileno(), 65536)
                if not chunk:
                    break
                buffer += chunk
                while b"\n" in buffer:
                    line, buffer = buffer.split(b"\n", 1)
                    if not line.strip():
                        continue
                    message = json.loads(line)
                    event_log.write(line.decode("utf-8") + "\n")
                    event_log.flush()
                    if "event" in message:
                        events.append(message)
                    if "QMP" in message and not capabilities:
                        send_qmp(process, {"execute": "qmp_capabilities", "id": "native-capabilities"})
                        capabilities = True
                    if message.get("id") == "native-capabilities":
                        assert "return" in message, message
                        admitted = True
                        save(case / "control-ready.json", {"qmp_events_recorded": True,
                             "transport": "stdio-file-mailbox", "requests": str(directory / "requests")})
                    elif message.get("id") in inflight:
                        identity = message["id"]
                        qmp_response(directory, identity, line)
                        inflight.remove(identity)
            process.wait(timeout=15)
        except BaseException as error:
            failure, forced = repr(error), True
            if process and process.poll() is None:
                process.kill()
                process.wait(timeout=10)
        finally:
            if process:
                if process.stdin:
                    process.stdin.close()
                if process.stdout:
                    process.stdout.close()
            # A transport failure is an explicit command failure, never a
            # fabricated HMP success. This also unblocks waiting frontends.
            for identity in inflight:
                value = {"id": identity, "error": {"class": "GenericError", "desc": "QMP process exited before response"}}
                qmp_response(directory, identity, json.dumps(value).encode("utf-8"))
            guest = [event for event in events if event.get("event") == "SHUTDOWN" and
                     event.get("data", {}).get("guest") is True and
                     event.get("data", {}).get("reason") == "guest-shutdown"]
            save(case / "vm-result.json", {"returncode": process.returncode if process else None,
                 "guest_shutdown": guest, "forced_stop": forced or (case / "stop-requested.json").exists(),
                 "failure": failure, "runtime_seconds": time.time() - started,
                 "source_iso_unchanged": sha(case / "source.iso") ==
                     next(item["source_iso_sha256"] for item in plan["cases"] if item["bus"] == bus)})


def launch(work, plan, bus):
    required("qemu-system-x86_64")
    case, record = case_for(work, plan, bus)
    assert not (case / "supervisor.json").exists() and not (case / "serial.log").exists(), "case was already attempted"
    if not plan.get("boot_installed"):
        if plan.get("partition_fixture"):
            assert not record["target_initially_zero"]
            assert sha(case / "data.img") == record["target_initial_sha256"], "seeded fixture changed"
            if plan.get("esp_disk"):
                assert sha(case / "esp-disk.img") == plan["esp_disk"]["sha256"], "ESP fixture changed"
        else:
            assert sha(case / "data.img") == checks.base.zero_digest(plan["target_bytes"]), "target must still be entirely zero"
    for item in plan["cases"]:
        other = work / item["bus"]
        assert not (other / "supervisor.json").exists() or (other / "vm-result.json").exists(), "only one VM at a time"
    with (case / "supervisor.log").open("x") as output:
        child = subprocess.Popen([sys.executable, str(Path(__file__)), "_supervise", "--work", str(work), "--bus", bus],
                                 stdin=subprocess.DEVNULL, stdout=output, stderr=output, start_new_session=True)
    save(case / "supervisor.json", {"pid": child.pid})
    deadline = time.monotonic() + 40
    while not (case / "control-ready.json").exists():
        assert child.poll() is None and time.monotonic() < deadline, "supervisor failed; inspect supervisor.log/qemu.log"
        time.sleep(0.1)
    print(bus, "running; QMP stdio mailbox:", case / "mailbox", flush=True)


def monitor(case, command):
    assert (case / "control-ready.json").exists(), "QMP supervisor is not ready"
    assert not (case / "vm-result.json").exists(), "QMP process already exited"
    directory = mailbox(case)
    identity = uuid.uuid4().hex
    save(directory / "requests" / (identity + ".json"),
         {"execute": "human-monitor-command", "arguments": {"command-line": command}, "id": identity})
    response = directory / "responses" / (identity + ".json")
    deadline = time.monotonic() + 20
    while not response.exists():
        if (case / "vm-result.json").exists():
            if command == "quit":
                return ""  # Explicit failure cleanup may close QMP immediately.
            raise AssertionError("QMP exited before command response: " + identity)
        assert time.monotonic() < deadline, "QMP mailbox timeout: " + identity
        time.sleep(0.02)
    value = json.loads(response.read_text())
    assert value.get("id") == identity and "error" not in value, value
    result = value.get("return")
    assert isinstance(result, str), value
    assert "unknown command" not in result.lower() and "error:" not in result.lower(), result
    return result


def ppm(path):
    data = path.read_bytes()
    match = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", data)
    assert match, "unsupported QEMU PPM screenshot"
    width, height = map(int, match.groups())
    pixels = data[match.end():]
    assert len(pixels) == width * height * 3
    return width, height, pixels


def screenshot(case, name="screen"):
    directory = case / "screens"
    directory.mkdir(exist_ok=True)
    stamp = str(time.time_ns()) + "-" + name
    raw, output = directory / (stamp + ".ppm"), directory / (stamp + ".png")
    monitor(case, "screendump " + str(raw))
    width, height, pixels = ppm(raw)

    def chunk(kind, content):
        return struct.pack(">I", len(content)) + kind + content + struct.pack(">I", zlib.crc32(kind + content) & 0xffffffff)

    rows = b"".join(b"\0" + pixels[y * width * 3:(y + 1) * width * 3] for y in range(height))
    output.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
                       chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
    body = b"".join(pixels[(y * width + 24) * 3:(y * width + width - 24) * 3]
                    for y in range(112, max(113, height - 142)))
    green = sum(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] == b"\x1e\xad\x63"
                for y in range(145, min(190, height)) for x in range(40, max(41, width - 40)))
    red = sum(pixels[(y * width + x) * 3:(y * width + x) * 3 + 3] == b"\xd6\x45\x45"
              for y in range(145, min(190, height)) for x in range(40, max(41, width - 40)))
    result = {"png": str(output), "sha256": sha(output), "width": width, "height": height,
              "panel_sha256": hashlib.sha256(body).hexdigest(), "success_title_green_pixels": green,
              "failure_title_red_pixels": red}
    result["progress_bar_pixels"] = sum(
        pixels[(212 * width + x) * 3:(212 * width + x) * 3 + 3] == b"\x13\x6f\xdc"
        for x in range(45, width - 44)) if height > 226 else 0
    save(case / "latest-screen.json", result)
    return result


def serial(case):
    content = (case / "serial.log").read_text(errors="replace") if (case / "serial.log").exists() else ""
    for marker in ("Page fault virtual address (cr2)", "NATIVE_INSTALLER_WINDOW", "KERNEL PANIC", "Assertion failed",
                   "WSOD HALTED",
                   "no system-root fallback", "installer: native user launch result=-",
                   "graphics: installer launch result=-"):
        assert marker not in content, "guest fault or forbidden probe: " + marker
    return content


def wait_for(case, predicate, timeout, label):
    deadline, report = time.monotonic() + timeout, 0
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        assert not (case / "vm-result.json").exists(), "VM exited before " + label
        if time.monotonic() - report >= 30:
            print(case.name, "waiting for", label, flush=True)
            report = time.monotonic()
        time.sleep(0.2)
    raise AssertionError("timeout waiting for " + label + "; inspect " + str(case))


def move_click(case, x, y, scale):
    # Native mouse preferences scale PS/2 deltas; --mouse-scale describes the
    # guest multiplier. Small events avoid PS/2 overflow and cursor coalescing.
    assert scale > 0 and x >= 0 and y >= 0
    monitor(case, "mouse_button 0")
    for _ in range(32):
        monitor(case, "mouse_move -100 -100")
        time.sleep(0.01)
    dx, dy = round(x / scale), round(y / scale)
    while dx or dy:
        ax, ay = min(32, dx), min(32, dy)
        monitor(case, f"mouse_move {ax} {ay}")
        dx, dy = dx - ax, dy - ay
        time.sleep(0.02)
    monitor(case, "mouse_button 1")
    time.sleep(0.1)
    monitor(case, "mouse_button 0")


def changed_panel(case, before, timeout, stable_frames=2):
    previous, stable = None, 0

    def changed():
        nonlocal previous, stable
        serial(case)
        image = screenshot(case, "render")
        value = image["panel_sha256"]
        stable = stable + 1 if value == previous and value != before else 0
        previous = value
        return image if value != before and stable >= stable_frames else None

    return wait_for(case, changed, timeout, "a changed and stable rendered page")


def wait_ready(case, timeout):
    def ready():
        content = serial(case)
        return (re.search(r"installer: root publication result=0 .*published=1", content) and
                re.search(r"installer: native user launch result=([0-9]+)(?:\s|$)", content) and
                re.search(r"graphics: installer launch result=([0-9]+)(?:\s|$)", content) and
                "Creating User Process. Process Name: installer" in content)

    wait_for(case, ready, timeout, "production private root publication and native user launch")
    time.sleep(2)
    image = screenshot(case, "ready")
    assert image["width"] >= 640 and image["height"] >= 480, "installer disabled by small display"
    return image


def wait_success(case, plan, timeout):
    next_capture = 0

    def success():
        nonlocal next_capture
        content = serial(case)
        durable = re.search(r"FACTORY: phase=12 records=(\d+) data=(\d+)", content)
        if not durable:
            if "FACTORY:" in content and time.monotonic() >= next_capture:
                next_capture = time.monotonic() + 5
                image = screenshot(case, "job-progress")
                history_path = case / "progress-screen-history.json"
                history = json.loads(history_path.read_text()) if history_path.exists() else []
                history.append({"time": time.time(), "blue_bar_pixels": image.get("progress_bar_pixels", 0),
                                "png": image["png"]})
                save(history_path, history)
                if image.get("failure_title_red_pixels", 0) >= 12:
                    save(case / "failure-screen.json", image)
                    raise AssertionError("native installer reported an error; inspect " + image["png"])
            return None
        assert tuple(map(int, durable.groups())) == (plan["records"], plan["package_data_bytes"])
        if time.monotonic() < next_capture:
            return None
        next_capture = time.monotonic() + 2
        image = screenshot(case, "job-status")
        assert image.get("failure_title_red_pixels", 0) < 12, "native query reported an error after phase 12"
        # This unique green heading is only drawn by the production UI after
        # native QUERY returns SUCCEEDED/error0/ACTIVATION_DURABLE and no
        # IO_FAILED/OUTCOME_UNKNOWN. Factory phase alone is insufficient.
        if image["success_title_green_pixels"] < 12:
            return None
        result = {"real_gui_native_query_success": True, "factory_activation_durable": True,
                  "records": int(durable[1]), "package_data_bytes": int(durable[2]), "screen": image}
        save(case / "success-screen.json", result)
        return result

    return wait_for(case, success, timeout, "native durable success heading and factory phase 12")


def run_case(work, plan, bus, timeout, scale):
    case, _ = case_for(work, plan, bus)
    launch(work, plan, bus)
    try:
        interact(work, plan, bus, "auto", timeout, scale)
        return verify(work, plan, bus)
    finally:
        # A failed run preserves its partially written disk and evidence. Stop
        # only this owned VM while its foreground supervisor can record cleanup.
        if not (case / "vm-result.json").exists():
            save(case / "stop-requested.json", {"failure_cleanup": True})
            monitor(case, "quit")
            deadline = time.monotonic() + 30
            while not (case / "vm-result.json").exists() and time.monotonic() < deadline:
                time.sleep(0.1)


def wait_shutdown(case, timeout):
    deadline = time.monotonic() + timeout
    while not (case / "vm-result.json").exists():
        serial(case)
        assert time.monotonic() < deadline, "guest did not shut down; inspect the last screenshot"
        time.sleep(0.2)
    result = json.loads((case / "vm-result.json").read_text())
    assert result["returncode"] == 0 and result["guest_shutdown"] and not result["forced_stop"]
    assert result["failure"] is None and result["source_iso_unchanged"]
    return result


def interact(work, plan, bus, action, timeout, scale=1.0, x=None, y=None):
    case, _ = case_for(work, plan, bus)
    if action == "wait-shutdown":
        return wait_shutdown(case, timeout)
    assert not (case / "vm-result.json").exists(), "guest already exited"
    if action == "stop":
        save(case / "stop-requested.json", {"failure_cleanup": True})
        monitor(case, "quit")
        return
    if action == "enter":
        return monitor(case, "sendkey ret")
    if action == "screenshot":
        result = screenshot(case)
        print(json.dumps(result, indent=2), flush=True)
        return result
    if action == "wait-ready":
        return wait_ready(case, timeout)
    if action == "wait-success":
        return wait_success(case, plan, timeout)
    if action == "auto":
        # The production EFI menu starts automatically. A delayed Enter could
        # reach the already-started GUI now that bulk loading is gone and
        # accidentally open its confirmation page before filesystem selection.
        wait_ready(case, timeout)
        if plan.get("streaming_source"):
            content = serial(case)
            loaded = re.search(r"Installer package system-index\.pak: OK bytes=(\d+) read=(\d+)", content)
            assert loaded and loaded[1] == loaded[2] and int(loaded[1]) <= 64 * MIB
            assert "Installer package system-payload.pak: OK" not in content, "bulk source was loaded into RAM"
            save(case / "bootstrap-source-budget.json", {
                "memory_mib": plan.get("memory_mib", 2048), "source_index_bytes": int(loaded[1]),
                "resident_gui_package_bytes": plan["inputs"]["root_pak"]["bytes"],
                "on_media_system_bytes": plan["inputs"]["system_pak"]["bytes"],
                "bulk_system_loaded_into_ram": False})
        if plan.get("filesystem") == "fat32":
            monitor(case, "sendkey f3")
            time.sleep(1)
            screenshot(case, "fat32-selected")
        if plan.get("keyboard_control"):
            native_keys = (("english", "f2"), ("next", "ret"), ("submit", "f8"))
            for step, key in native_keys:
                before = screenshot(case, "before-" + step)
                monitor(case, "sendkey " + key)
                image = changed_panel(case, before["panel_sha256"], 60, 0 if step == "submit" else 2)
                if step in ("next", "submit"):
                    save(case / ("confirm-screen.json" if step == "next" else "submitted-screen.json"), image)
            wait_success(case, plan, timeout)
            monitor(case, "sendkey f12")
            return wait_shutdown(case, 120)
        for step in ("english", "target", "next", "submit", "wait-success", "poweroff"):
            interact(work, plan, bus, step, timeout, scale)
        return wait_shutdown(case, 120)
    before = screenshot(case, "before-" + action)
    width, height = before["width"], before["height"]
    assert width >= 640 and height >= 480
    coordinates = {"english": (width - 147, 40), "target": (200, 186),
                   "next": (width - 117, height - 40), "submit": (width - 143, height - 40),
                   "poweroff": (width - 117, height - 40)}
    if action == "submit":
        assert (case / "confirm-screen.json").exists(), "run next and wait for its new rendered page first"
    if action == "poweroff":
        assert (case / "success-screen.json").exists() and before["success_title_green_pixels"] >= 12
    if action == "click":
        assert x is not None and y is not None and x < width and y < height
        position = x, y
    else:
        position = coordinates[action]
    move_click(case, *position, scale)
    if action == "next":
        image = changed_panel(case, before["panel_sha256"], min(timeout, 45))
        save(case / "confirm-screen.json", image)
    elif action == "submit":
        image = changed_panel(case, before["panel_sha256"], min(timeout, 90), stable_frames=0)
        save(case / "submitted-screen.json", image)
    elif action == "poweroff":
        return wait_shutdown(case, 120)
    else:
        time.sleep(1)
        return screenshot(case, "after-" + action)


def verify(work, plan, bus):
    case, _ = case_for(work, plan, bus)
    return verify_disk_after_shutdown(work, plan, bus, wait_shutdown(case, 1))


def verify_disk_after_shutdown(work, plan, bus, shutdown):
    """Shared disk oracle; callers must independently prove actual guest power-off.

    QEMU supplies its recorded guest SHUTDOWN event. VMware validation supplies
    its reviewed success framebuffer, guest-requested power-off log, VMX exit
    status and released disk locks, without inventing a QMP event.
    """
    if shutdown.get("transport") == "vmware":
        assert shutdown.get("guest_requested_poweroff") and shutdown.get("vmx_exit_code") == 0
        assert shutdown.get("disk_locks_released") and shutdown.get("source_iso_unchanged")
    else:
        assert shutdown.get("guest_shutdown") and shutdown.get("returncode") == 0
        assert not shutdown.get("forced_stop") and shutdown.get("failure") is None
        assert shutdown.get("source_iso_unchanged")
    required("sgdisk", "e2fsck", "fsck.fat", "debugfs", "mtype")
    case, record = case_for(work, plan, bus)
    assert (case / "success-screen.json").exists(), "durable native UI result was not observed"
    assert not (case / "offline-result.json").exists(), "offline verification was already attempted/completed"
    disk = case / "data.img"
    assert disk.stat().st_size == plan["target_bytes"] and sha(disk) != record["target_initial_sha256"]
    layout = images.partition_layout("ext4", plan["target_bytes"] // MIB, 64)
    if plan.get("partitioned"):
        _, entries = checks.base.gpt(disk)
        assert len(entries) == 2 and entries[0]["type"] == str(images.ROOT_TYPE_GUID)
        assert entries[1]["type"] == str(images.ESP_TYPE_GUID)
        assert entries[1]["offset"] == MIB and entries[1]["size"] == 100 * MIB
        assert entries[0]["offset"] == 101 * MIB
        layout = [("XJ380", entries[0]["offset"] // 512,
                   (entries[0]["offset"] + entries[0]["size"]) // 512 - 1, "8300"),
                  ("EFI System Partition", entries[1]["offset"] // 512,
                   (entries[1]["offset"] + entries[1]["size"]) // 512 - 1, "ef00")]
    fat32 = plan.get("filesystem") == "fat32"
    if fat32:
        name, first, last, _ = layout[0]
        layout[0] = (name, first, last, "0700")
    disk_guid, partitions = checks.base.gpt(disk)
    assert len(partitions) == 2
    root, esp = case / "root.img", case / "esp.img"
    for output, (_, first, last, _) in zip((root, esp), layout):
        assert not output.exists(), "use a fresh verification directory; partition snapshot already exists"
        checks.sparse_partition(disk, output, first * 512, (last - first + 1) * 512)
    binding_bytes = run("mtype", "-i", esp, "::/EFI/XJ380/root.bin").stdout
    binding = images.parse_root_binding(binding_bytes)
    expected = {"disk": binding["disk_guid"], "root": binding["root_guid"], "esp": binding["esp_guid"]}
    if not fat32:
        expected["filesystem"] = binding["filesystem_uuid"]
    assert len(set(expected.values())) == len(expected) and all(value.int and value.version == 4 for value in expected.values())
    assert str(expected["disk"]) == disk_guid
    images.verify_gpt(disk, layout, expected)
    gpt = run("sgdisk", "-v", disk)
    assert b"No problems found" in gpt.stdout
    (case / "gpt-check.log").write_bytes(gpt.stdout + gpt.stderr)
    for program, image in (("fsck.fat" if fat32 else "e2fsck", root), ("fsck.fat", esp)):
        result = run(program, "-fn" if program == "e2fsck" else "-n", image)
        (case / (program + ".log")).write_bytes(result.stdout + result.stderr)
    manifest = json.loads((work / "manifest.json").read_text())
    if fat32:
        with root.open("rb") as stream:
            bpb = stream.read(512)
        assert bpb[82:90] == b"FAT32   " and struct.unpack_from("<I", bpb, 67)[0] == binding["volume_id"]
        exported = case / "fat32-readback"
        exported.mkdir()
        export_fat32_tree(root, exported)
        expected_paths = {bytes.fromhex(entry["path_hex"]).decode("utf-8"): entry for entry in manifest}
        observed = {"/" + str(path.relative_to(exported)): path for path in exported.rglob("*")}
        expected_paths.pop("/", None)
        assert set(observed) == set(expected_paths), (set(observed) - set(expected_paths), set(expected_paths) - set(observed))
        for path, entry in expected_paths.items():
            actual = observed[path]
            assert actual.is_dir() == (entry["kind"] == encoder.DIRECTORY), path
            if actual.is_file():
                assert actual.stat().st_size == entry["bytes"] and sha(actual) == entry["sha256"], path
        tree = {"records": len(expected_paths), "complete_namespace_and_file_content_verified": True}
    else:
        with root.open("rb") as stream:
            stream.seek(1024)
            superblock = stream.read(1024)
        assert struct.unpack_from("<H", superblock, 56)[0] == 0xef53
        assert not (struct.unpack_from("<I", superblock, 96)[0] & 4), "journal recovery flag remains set"
        assert struct.unpack_from("<I", superblock, 232)[0] == 0, "orphan chain remains set"
        assert uuid.UUID(bytes=superblock[104:120]) == expected["filesystem"]
        tree = checks.verify_tree(root, manifest, case)
    kernel = run("mtype", "-i", esp, "::/EFI/XJ380/kernel.krl" if plan.get("partitioned") else "::/system/kernel.krl").stdout
    loader = run("mtype", "-i", esp, "::/EFI/XJ380/BOOTX64.EFI" if plan.get("partitioned") else "::/EFI/BOOT/BOOTX64.EFI").stdout
    assert hashlib.sha256(kernel).hexdigest() == plan["inputs"]["kernel"]["sha256"]
    assert hashlib.sha256(loader).hexdigest() == plan["inputs"]["efi"]["sha256"]
    assert (binding["kernel_size"], binding["kernel_crc32c"]) == (len(kernel), encoder.crc32c(kernel))
    absent = subprocess.run(["mtype", "-i", str(esp), "::/system/activept.cfk"], capture_output=True)
    assert absent.returncode, "legacy root marker must not be installed in the minimal ESP"
    (case / "binding.bin").write_bytes(binding_bytes)
    unchanged(plan)
    result = {"result": "PASS", "bus": bus, "production_efi_private_root_gui_native_syscall_worker": True,
              "guest_shutdown": shutdown, "gpt_crc_and_binding_identities_verified": True,
              "root_fsck_exit": 0, "esp_fsck_exit": 0, "journal_recovery_needed": False, "orphan": 0,
              "tree": tree, "binding_kernel_efi_exact": True, "source_iso_unchanged": True,
              "target_initially_zero": True, "target_sha256": sha(disk), "probe_kernel": False,
              "ready_override": False, "ninja_invoked": False, "host_ext4_formatter_used": False,
              "preparation_runner_sha256": plan["runner_sha256"], "execution_runner_sha256": sha(Path(__file__))}
    save(case / "offline-result.json", result)
    print(bus, "production GUI/native install and independent Linux readback PASS", flush=True)
    return result


def cold_boot(work, plan, bus, timeout):
    """Boot an owned installed clone using its actual registered vendor entry.

    No installer source is attached and the generic fallback is renamed only
    in the clone. Host quit after observing login is a smoke-test stop, not a
    fabricated guest-shutdown result; the audited installation is untouched.
    """
    original, _ = case_for(work, plan, bus)
    assert plan.get("partitioned") and (original / "offline-result.json").exists()
    destination = work / "installed-boot"
    assert not destination.exists(), "cold boot was already attempted"
    destination = owned_work(destination)
    case = destination / "ahci"
    case.mkdir()
    run("cp", "--reflink=auto", "--sparse=always", original / "data.img", case / "data.img")
    shutil.copyfile(original / "firmware.fd", case / "firmware.fd")
    _, entries = checks.base.gpt(case / "data.img")
    esp = next(e for e in entries if e["type"] == str(images.ESP_TYPE_GUID))
    run("mren", "-i", str(case / "data.img") + "@@" + str(esp["offset"]),
        "::/EFI/BOOT/BOOTX64.EFI", "::/EFI/BOOT/ORIGINAL.EFI")
    (case / "source.iso").symlink_to((original / "source.iso").resolve())
    shutil.copyfile(work / "manifest.json", destination / "manifest.json")
    boot_plan = json.loads(json.dumps(plan))
    boot_plan.update(work=str(destination), boot_installed=True, boot_entry_only=True, installed_bus=bus,
                     cases=[{"bus": "ahci", "source_iso": str(case / "source.iso"),
                             "source_iso_sha256": sha(case / "source.iso")}])
    save(destination / "plan.json", boot_plan)
    launch(destination, boot_plan, "ahci")
    try:
        def logged_in():
            content = serial(case)
            return ("Bound root descriptor and ESP kernel verified." in content and
                    "Mount bound ext4 root OK" in content and
                    "Creating User Process. Process Name: login" in content)
        wait_for(case, logged_in, timeout, "registered EFI entry, bound root and normal login launch")
        time.sleep(2)
        result = {"result": "PASS", "installer_source_attached": False, "fallback_loader_renamed": True,
                  "registered_vendor_entry_booted": True, "bound_root_mounted": True,
                  "login_launched": True, "screen": screenshot(case, "installed-login")}
        save(destination / "result.json", result)
        print("Installed cold boot PASS:", destination / "result.json", flush=True)
        return result
    finally:
        if not (case / "vm-result.json").exists():
            save(case / "stop-requested.json", {"host_stop_after_boot_smoke": True})
            monitor(case, "quit")
            wait_for(case, lambda: (case / "vm-result.json").exists(), 30, "cold-boot host stop")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("phase", choices=("prepare", "launch", "interact", "verify", "cold-boot", "run", "all", "_supervise"))
    parser.add_argument("--work", type=Path)
    parser.add_argument("--root-pak", type=Path)
    parser.add_argument("--source-iso", type=Path, help="test this exact built ISO instead of creating a carrier")
    parser.add_argument("--source-transport", choices=("optical", "usb", "usb2", "usb-hub", "usb-iso"), default="optical")
    parser.add_argument("--usb-mib", type=int, default=8192, help="writable USB clone capacity; input ISO is unchanged")
    parser.add_argument("--kernel", type=Path, help="frozen production kernel matching the packages")
    parser.add_argument("--efi", type=Path, help="frozen production EFI loader matching the packages")
    parser.add_argument("--system-pak", type=Path)
    parser.add_argument("--boot-root", type=Path, help="independent EFI/XJ380 files for partition media")
    parser.add_argument("--filesystem", choices=("ext4",), default="ext4")
    parser.add_argument("--target-mib", type=int, default=768)
    parser.add_argument("--memory-mib", type=int, default=2048, help="guest RAM; default validates a 2 GiB machine")
    parser.add_argument("--cpu", default="max", help="QEMU CPU model, or default to omit -cpu")
    parser.add_argument("--virtio-rng", action="store_true", help="test CPU-independent host entropy in the real installer")
    parser.add_argument("--keyboard", action="store_true", help="use the real F2/Enter/F8/F12 UI controls")
    parser.add_argument("--bios", type=Path, default=ROOT / "OVMF.fd")
    parser.add_argument("--esp-mib", type=int, default=0,
                        help="El Torito source FAT size; partition installer creates a 100 MiB target ESP")
    parser.add_argument("--buses", choices=("ahci", "nvme"), nargs="+", default=["ahci", "nvme"])
    parser.add_argument("--bus", choices=("ahci", "nvme"), default="ahci")
    parser.add_argument("--timeout", type=int, default=1800)
    parser.add_argument("--mouse-scale", type=float, default=1.0, help="guest PS/2 preference multiplier")
    parser.add_argument("--action", choices=("auto", "enter", "wait-ready", "screenshot", "english", "target", "next",
                        "submit", "wait-success", "poweroff", "wait-shutdown", "click", "stop"), default="screenshot")
    parser.add_argument("--x", type=int)
    parser.add_argument("--y", type=int)
    args = parser.parse_args()
    assert args.timeout > 0 and args.mouse_scale > 0 and args.memory_mib >= 256
    if args.phase in ("prepare", "all"):
        assert args.root_pak and args.system_pak, "both --root-pak PAK1 and --system-pak PAK2 are required"
    else:
        assert args.work, "an existing --work directory is required"
    work = owned_work(args.work or tempfile.mkdtemp(prefix="xj380-native-gui-"))
    print("Production native installer workspace:", work, flush=True)
    if args.phase == "_supervise":
        return supervise(work, args.bus)
    if args.phase in ("prepare", "all"):
        plan = prepare(args, work)
        if args.phase == "prepare":
            print("Prepared only; no build or VM ran.", flush=True)
            return
    else:
        plan = load(work, full=args.phase != "run")
    try:
        if args.phase == "launch":
            launch(work, plan, args.bus)
        elif args.phase == "interact":
            interact(work, plan, args.bus, args.action, args.timeout, args.mouse_scale, args.x, args.y)
        elif args.phase == "verify":
            verify(work, plan, args.bus)
        elif args.phase == "cold-boot":
            cold_boot(work, plan, args.bus, args.timeout)
        elif args.phase == "run":
            # Keep the initiating process alive in sandboxed PID namespaces;
            # detached launch/interact phases may otherwise lose their child VM.
            run_case(work, plan, args.bus, args.timeout, args.mouse_scale)
        elif args.phase == "all":
            results = []
            for item in plan["cases"]:
                results.append(run_case(work, plan, item["bus"], args.timeout, args.mouse_scale))
            save(work / "results.json", {"result": "PASS", "cases": results})
    finally:
        unchanged(plan)


if __name__ == "__main__":
    main()
