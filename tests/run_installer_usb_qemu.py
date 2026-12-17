#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot the exact production hybrid ISO into the native GUI from writable USB clones.

All VM media and screenshots live in an owned /tmp directory. The supplied ISO
and packages are read-only inputs. --install additionally exercises the real
GUI worker, guest power-off, and existing independent offline target readback.
"""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
from types import SimpleNamespace
import uuid

import run_installer_native_qemu as native


def freeze_inputs(iso, work):
    """Test one exact image even if another build updates the workspace outputs."""
    frozen = work / "frozen-source.iso"
    shutil.copyfile(iso, frozen)
    directory = work / "inputs"
    directory.mkdir()
    outer = subprocess.run(["xorriso", "-indev", str(frozen), "-ls", "/installer"], capture_output=True)
    if outer.returncode == 0:
        subprocess.run(["xorriso", "-osirrox", "on", "-indev", str(frozen),
                        "-extract", "/installer", str(directory / "installer"),
                        "-extract", "/EFI/BOOT/BOOTX64.EFI", str(directory / "BOOTX64.EFI")],
                       check=True, capture_output=True)
        return frozen, {"efi": directory / "BOOTX64.EFI",
                        "kernel": directory / "installer/installer-kernel.elf",
                        "root_pak": directory / "installer/installer-root.pak",
                        "system_pak": directory / "installer/system-payload.pak",
                        "boot_root": directory / "installer/boot-files"}
    with frozen.open("rb") as stream:
        stream.seek(512)
        header = stream.read(512)
        assert header[:8] == b"EFI PART", "a hybrid ISO with an EFI partition is required"
        table, count, entry_bytes = struct.unpack_from("<QII", header, 72)
        assert 0 < count <= 4096 and entry_bytes == 128
        stream.seek(table * 512)
        entries = stream.read(count * entry_bytes)
    matches = [entry for at in range(0, len(entries), entry_bytes)
               if (entry := entries[at:at + entry_bytes])[:16] ==
               uuid.UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b").bytes_le]
    assert len(matches) == 1
    first, last = struct.unpack_from("<QQ", matches[0], 32)
    assert first <= last and (last + 1) * 512 <= frozen.stat().st_size
    files = {"efi": "EFI/BOOT/BOOTX64.EFI", "kernel": "installer/installer-kernel.elf",
             "root_pak": "installer/installer-root.pak", "system_pak": "installer/system-payload.pak"}
    paths = {}
    for key, name in files.items():
        paths[key] = directory / Path(name).name
        subprocess.run(["mcopy", "-i", f"{frozen}@@{first * 512}", "::/" + name, str(paths[key])], check=True)
    # Version 2 sources carry independent boot files. Freeze their exact bytes
    # as well, so later workspace rebuilds cannot invalidate a completed run.
    boot = directory / "boot-files/EFI/XJ380"
    boot.mkdir(parents=True)
    copied = []
    for name in ("BOOTX64.EFI", "kernel.krl"):
        result = subprocess.run(["mcopy", "-i", f"{frozen}@@{first * 512}",
                                 "::/installer/boot-files/EFI/XJ380/" + name, str(boot / name)],
                                capture_output=True)
        copied.append(result.returncode == 0)
    assert all(copied) or not any(copied), "incomplete independent boot tree"
    if all(copied):
        paths["boot_root"] = directory / "boot-files"
    return frozen, paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-iso", type=Path, default=native.ROOT / "XJ380-installer.iso")
    parser.add_argument("--work", type=Path)
    parser.add_argument("--modes", nargs="+", choices=("usb", "usb2", "usb-hub", "usb-iso", "optical"),
                        default=["usb", "usb-iso", "optical"])
    parser.add_argument("--root-pak", type=Path)
    parser.add_argument("--system-pak", type=Path)
    parser.add_argument("--kernel", type=Path)
    parser.add_argument("--efi", type=Path)
    parser.add_argument("--boot-root", type=Path)
    parser.add_argument("--target-mib", type=int, default=8192)
    parser.add_argument("--target-bus", choices=("ahci", "nvme"), default="ahci")
    parser.add_argument("--accel", choices=("tcg", "kvm"), default="tcg",
                        help="use KVM with the host CPU for both installation and cold boot")
    parser.add_argument("--usb-mib", type=int, default=8192)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--install", action="store_true")
    parser.add_argument("--cold-boot", action="store_true", help="also boot each installed target without its source")
    parser.add_argument("--disconnect", action="store_true", help="also unplug a USB source after GUI entry")
    parser.add_argument("--late-source", action="store_true",
                        help="remove USB after EFI loading, then reconnect during the bootstrap rescan")
    args = parser.parse_args()
    if args.install and args.late_source:
        parser.error("--late-source exercises GUI entry and cannot be combined with --install")
    # Reuse the package builder's bounded host-only CRC accelerator. The
    # independent decoder/re-encoder still checks every byte of the real PAK.
    index_tools = native.imported("usb_runner_index_tools", native.ROOT / "tools/make_installer_stream_index.py")
    crc = index_tools.CRC()
    native.encoder.crc32c = crc.digest
    work = native.owned_work(args.work or tempfile.mkdtemp(prefix="xj380-usb-installer-"))
    results = []
    print("USB installer evidence:", work, flush=True)
    args.source_iso, inputs = freeze_inputs(args.source_iso, work)
    for key, value in inputs.items():
        if getattr(args, key) is None:
            setattr(args, key, value)
    for mode in args.modes:
        print("Preparing", mode, flush=True)
        directory = native.owned_work(work / mode)
        settings = SimpleNamespace(root_pak=args.root_pak, system_pak=args.system_pak,
                                   kernel=args.kernel, efi=args.efi, boot_root=args.boot_root, bios=native.ROOT / "OVMF.fd",
                                   filesystem="ext4", source_iso=args.source_iso, source_transport=mode,
                                   usb_mib=args.usb_mib, target_mib=args.target_mib, memory_mib=2048,
                                   accel=args.accel, virtio_rng=True, keyboard=True, esp_mib=0, buses=[args.target_bus])
        plan = native.prepare(settings, directory)
        if args.install:
            results.append(native.run_case(directory, plan, args.target_bus, args.timeout, 1.0))
            if args.cold_boot:
                native.cold_boot(directory, plan, args.target_bus, args.timeout)
            continue
        case = directory / args.target_bus
        native.launch(directory, plan, args.target_bus)
        try:
            if args.late_source and mode != "optical":
                # Poll quickly enough to remove the source before native USB
                # enumeration, after EFI has finished all package reads.
                deadline = time.monotonic() + args.timeout
                while "Kernel Read Success." not in native.serial(case):
                    assert time.monotonic() < deadline, "timeout waiting for EFI kernel load"
                    assert not (case / "vm-result.json").exists(), "VM exited during EFI load"
                    time.sleep(0.002)
                native.monitor(case, "device_del installer-source")
                native.wait_for(case, lambda: "xhci: waiting for installer USB source" in native.serial(case),
                                args.timeout, "bootstrap wait for missing USB")
                time.sleep(0.2)
                # QEMU auto-deletes a legacy -drive backend with its device.
                # Reopen only this case's owned writable clone for reconnect.
                native.monitor(case, "drive_add 0 if=none,id=source-late,format=raw,cache=writeback," +
                               "readonly=off,file=" + str(case / "source.iso"))
                port = "1.2" if mode == "usb-hub" else "1"
                native.monitor(case, "device_add usb-storage,id=installer-source,bus=sourceusb.0," +
                               f"port={port},drive=source-late,bootindex=0")
            image = native.wait_ready(case, args.timeout)
            content = native.serial(case)
            assert "Installer package system-index.pak: OK" in content
            assert "Installer package system-payload.pak: OK" not in content
            if mode != "optical":
                assert "usb: installer source protected" in content
                assert "hardware_read_only=0" in content, "ordinary writable USB must be covered"
            result = {"mode": mode, "pass": True, "screenshot": image,
                      "kernel_packages_and_source_validated": True, "bulk_payload_resident": False}
            if args.late_source and mode != "optical":
                assert "xhci: installer USB rescan result=0 attempts=" in content
                result["delayed_bootstrap_source_recovered"] = True
            if args.disconnect and mode != "optical":
                native.monitor(case, "device_del installer-source")
                native.wait_for(case, lambda: "usb: installer source disconnected" in native.serial(case),
                                30, "source disconnect tombstone")
                time.sleep(2)
                assert "Page fault virtual address" not in native.serial(case)
                result["disconnect_quarantined"] = True
            results.append(result)
            print(mode, "native installer GUI PASS", image["png"], flush=True)
        finally:
            native.interact(directory, plan, args.target_bus, "stop", 30, 1.0)
            native.wait_for(case, lambda: (case / "vm-result.json").exists(), 60, "host stop after GUI check")
        stopped = json.loads((case / "vm-result.json").read_text())
        assert stopped["source_iso_unchanged"], "source medium changed"
        assert native.sha(case / "data.img") == plan["cases"][0]["target_initial_sha256"]
        native.unchanged(plan)
        native.save(work / "results.json", {"result": "PASS", "scope": "native GUI entry", "cases": results})
    native.save(work / "results.json", {"result": "PASS",
                                       "scope": "native installation and offline readback" if args.install else
                                                "native GUI entry",
                                       "cases": results})
    print("PASS:", work / "results.json", flush=True)
    crc.close()


if __name__ == "__main__":
    main()
