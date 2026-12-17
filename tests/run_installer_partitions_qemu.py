#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Production GUI partition tools and shared-ESP cases on owned /tmp fixtures.

Uses an explicitly small synthetic root package with the unchanged production
kernel, loader and GUI root. This supplements the complete-system ISO test; it
does not claim a synthetic root can start the normal desktop. Host tools seed
only disposable initial media and inspect snapshots after native durable jobs.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import tempfile
import time
from types import SimpleNamespace

import run_installer_native_qemu as native

MIB = native.MIB
GUARD_FIRST, GUARD_BYTES = 480 * MIB, 16 * MIB
FOREIGN = {
    "EFI/Microsoft/Boot/bootmgfw.efi": b"Windows boot file fixture\0" * 137,
    "EFI/BOOT/BOOTX64.EFI": b"foreign fallback must survive\0" * 89,
    "foreign.keep": bytes(range(256)) * 127,
}


def key(case, value):
    native.monitor(case, "sendkey " + value)
    time.sleep(0.2)


def changed_key(case, value):
    before = native.screenshot(case, "before-" + value)
    key(case, value)
    return native.changed_panel(case, before["panel_sha256"], 30)


def seed(disk, same_disk=False, esp_only=False):
    native.run("sgdisk", "--clear", disk)
    if same_disk or esp_only:
        native.run("sgdisk", "-n", "1:2048:+100M", "-t", "1:ef00", "-c", "1:Existing ESP", disk)
        esp = disk.parent / (disk.stem + "-initial-esp.img")
        with esp.open("xb") as output:
            output.truncate(100 * MIB)
        native.run("mkfs.vfat", "-F", "32", esp)
        native.run("mmd", "-i", esp, "::/EFI", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot", "::/EFI/BOOT")
        for i, (name, data) in enumerate(FOREIGN.items()):
            file = disk.parent / (disk.stem + f"-foreign-{i}.bin")
            file.write_bytes(data)
            native.run("mcopy", "-i", esp, file, "::/" + name)
        with disk.open("r+b") as output, esp.open("rb") as source:
            output.seek(MIB)
            shutil.copyfileobj(source, output, MIB)
    if not esp_only:
        native.run("sgdisk", "-n", "3:983040:+16M", "-t", "3:0700", "-c", "3:Preserve", disk)
        if same_disk:
            native.run("sgdisk", "-n", "2:206848:919551", "-t", "2:8300", "-c", "2:Install here", disk)
        else:
            native.run("sgdisk", "-n", "1:2048:919551", "-t", "1:8300", "-c", "1:Install here", disk)
        with disk.open("r+b") as output:
            output.seek(GUARD_FIRST)
            for i in range(16):
                output.write(bytes([0x60 + i]) * MIB)


def range_hash(path, first, length):
    return native.checks.base.digest(path, first, length)


def wait_job(case):
    def complete():
        native.serial(case)
        image = native.screenshot(case, "tool-result")
        assert image["failure_title_red_pixels"] < 12, image["png"]
        return image if image["success_title_green_pixels"] >= 12 else None
    return native.wait_for(case, complete, 180, "native partition tool success")


def return_home(case):
    before = native.screenshot(case, "before-return")
    native.move_click(case, 80, before["height"] - 40, 1.0)
    return native.changed_panel(case, before["panel_sha256"], 30)


def tools(case):
    # Seeded first partition is selected. Format it with all four native
    # formatters, then delete it and recreate a bounded 128-MiB partition.
    outputs = []
    for filesystem, cycles in ((2, 0), (1, 3), (3, 1), (4, 2)):
        changed_key(case, "f6")
        for _ in range(cycles):
            key(case, "f6")
        changed_key(case, "f8")
        wait_job(case)
        snapshot = case / f"format-{filesystem}.img"
        native.checks.sparse_partition(case / "data.img", snapshot, MIB, 448 * MIB)
        if filesystem in (1, 2, 4):
            program = {1: "fsck.fat", 2: "e2fsck", 4: "ntfsfix"}[filesystem]
            result = native.run(program, "-fn" if filesystem == 2 else "-n", snapshot)
            (case / f"format-{filesystem}.log").write_bytes(result.stdout + result.stderr)
        else:
            with snapshot.open("rb") as stream:
                boot = stream.read(24 * 512)
            assert boot[3:11] == b"EXFAT   " and boot[:12 * 512] == boot[12 * 512:]
        outputs.append({"filesystem": filesystem, "native_job_succeeded": True})
        return_home(case)
    changed_key(case, "delete")
    changed_key(case, "f8")
    wait_job(case)
    return_home(case)
    changed_key(case, "f3")
    for digit in "128":
        key(case, digit)
    changed_key(case, "f8")
    wait_job(case)
    return_home(case)
    native.screenshot(case, "partition-tools-complete")
    return outputs


def check_install(case, plan, same_disk):
    _, entries = native.checks.base.gpt(case / "data.img")
    number = 2 if same_disk else 1
    root_entry = next(e for e in entries if e["index"] == number)
    assert root_entry["offset"] == (101 if same_disk else 1) * MIB
    assert root_entry["size"] == (348 if same_disk else 448) * MIB
    root = case / "installed-root.img"
    native.checks.sparse_partition(case / "data.img", root, root_entry["offset"], root_entry["size"])
    native.run("e2fsck", "-fn", root)
    native.checks.verify_tree(root, json.loads((case.parent / "manifest.json").read_text()), case)
    disk = case / ("data.img" if same_disk else "esp-disk.img")
    esp = case / "installed-esp.img"
    native.checks.sparse_partition(disk, esp, MIB, 100 * MIB)
    native.run("fsck.fat", "-n", esp)
    for name, expected in FOREIGN.items():
        assert native.run("mtype", "-i", esp, "::/" + name).stdout == expected, name
    for name, proof in (("BOOTX64.EFI", "efi"), ("kernel.krl", "kernel")):
        data = native.run("mtype", "-i", esp, "::/EFI/XJ380/" + name).stdout
        assert hashlib.sha256(data).hexdigest() == plan["inputs"][proof]["sha256"]
    binding = native.images.parse_root_binding(native.run("mtype", "-i", esp, "::/EFI/XJ380/root.bin").stdout)
    assert str(binding["root_guid"]) == root_entry["guid"]
    return {"root_uses_entire_selected_partition": True, "foreign_esp_files_preserved": True,
            "native_boot_registration_succeeded": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--cases", nargs="+", choices=("tools", "same-esp", "cross-esp"),
                        default=["tools", "same-esp", "cross-esp"])
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()
    work = native.owned_work(args.work or tempfile.mkdtemp(prefix="xj380-partition-vm-"))
    assert not (work / "fixture.pak").exists(), "use a fresh work directory"
    index = native.imported("partition_vm_index", native.ROOT / "tools/make_installer_stream_index.py")
    crc = index.CRC()
    native.encoder.crc32c = crc.digest
    fixture = work / "fixture-root"
    for name in ("apps", "system", "config"):
        (fixture / name).mkdir(parents=True)
    (fixture / "config/README.md").write_bytes(b"Disposable partition-management test root.\n")
    (fixture / "system/fixture.txt").write_bytes(bytes(range(256)) * 100)
    (fixture / "system/link").symlink_to("fixture.txt")
    package = work / "fixture.pak"
    package.write_bytes(native.encoder.encode(native.encoder.collect(fixture, package_format="pak2")))
    boot = work / "boot/EFI/XJ380"
    boot.mkdir(parents=True)
    frozen_root = work / "installer-root.pak"
    shutil.copyfile(native.ROOT / "out/installer-root.pak", frozen_root)
    for original, name in (("out/BOOTX64.efi", "BOOTX64.EFI"), ("out/kernel.krl", "kernel.krl")):
        shutil.copyfile(native.ROOT / original, boot / name)
    results = []
    assert 1 <= args.repeat <= 20
    for sequence, mode in enumerate(args.cases * args.repeat):
        label = mode if args.repeat == 1 else f"{mode}-{sequence}"
        directory = native.owned_work(work / label)
        settings = SimpleNamespace(root_pak=frozen_root, system_pak=package,
            kernel=boot / "kernel.krl", efi=boot / "BOOTX64.EFI", boot_root=boot.parents[1],
            bios=native.ROOT / "OVMF.fd", filesystem="ext4", target_mib=512, memory_mib=2048,
            cpu="max", virtio_rng=True, keyboard=True, esp_mib=256, buses=["ahci"])
        plan = native.prepare(settings, directory)
        case = directory / "ahci"
        seed(case / "data.img", same_disk=mode == "same-esp")
        if mode == "cross-esp":
            extra = case / "esp-disk.img"
            with extra.open("xb") as output:
                output.truncate(256 * MIB)
            seed(extra, esp_only=True)
            plan["esp_disk"] = {"sha256": native.sha(extra)}
        plan["partition_fixture"] = True
        plan["cases"][0]["target_initially_zero"] = False
        plan["cases"][0]["target_initial_sha256"] = native.sha(case / "data.img")
        native.save(directory / "plan.json", plan)
        guard = range_hash(case / "data.img", GUARD_FIRST, GUARD_BYTES)
        native.launch(directory, plan, "ahci")
        try:
            native.wait_ready(case, 180)
            changed_key(case, "f2")
            if mode == "tools":
                result = {"formats": tools(case)}
            else:
                if mode == "same-esp":
                    changed_key(case, "down")
                else:
                    # ESP selection changes the footer outside the shared
                    # runner's central-panel comparison region.
                    key(case, "f7")
                    time.sleep(1)
                    native.screenshot(case, "cross-disk-esp-selected")
                changed_key(case, "ret")
                changed_key(case, "f8")
                native.wait_success(case, plan, 180)
                key(case, "f12")
                native.wait_shutdown(case, 120)
                result = check_install(case, plan, mode == "same-esp")
            assert range_hash(case / "data.img", GUARD_FIRST, GUARD_BYTES) == guard
            results.append({"case": label, "pass": True, "neighbor_bytes_preserved": True, **result})
            native.save(work / "results.json", {"cases": results})
            print(label, "PASS", flush=True)
        except BaseException:
            if not (case / "vm-result.json").exists():
                native.screenshot(case, "failure")
                (case / "failure-registers.txt").write_text(native.monitor(case, "info registers"))
                symbols = native.run("nm", "-C", native.ROOT / "out/kernel.krl").stdout.decode()
                state = next(line.split()[0] for line in symbols.splitlines()
                             if line.endswith("(anonymous namespace)::states"))
                (case / "failure-cpu-states.txt").write_text(native.monitor(case, "x /512gx 0x" + state))
            raise
        finally:
            if not (case / "vm-result.json").exists():
                native.interact(directory, plan, "ahci", "stop", 30)
                native.wait_for(case, lambda: (case / "vm-result.json").exists(), 30, "owned VM stop")
        native.unchanged(plan)
    crc.close()
    print("Partition VM evidence:", work, flush=True)


if __name__ == "__main__":
    main()
