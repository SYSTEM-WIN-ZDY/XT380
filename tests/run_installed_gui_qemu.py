#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Cold-boot an owned copy of an installed disk with no ISO attached.

Uses ordinary login/OOBE and desktop input. No kernel probe, Ready override or
host filesystem repair. The VM is ended by host QMP quit after GUI evidence;
this runner does not claim a guest-initiated shutdown.
"""
import argparse
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import time

import run_installer_native_qemu as native


def type_ascii(case, value):
    keys = {"/": "slash", ".": "dot", "-": "minus", " ": "spc"}
    for character in value:
        native.monitor(case, "sendkey " + keys.get(character, character))
        time.sleep(0.12)  # HMP's default key release is 100 ms.


def prepare(args):
    source_work = args.install_work.resolve()
    original = native.load(source_work)
    source_case, _ = native.case_for(source_work, original, "ahci")
    assert (source_case / "offline-result.json").exists(), "verify the actual installation first"
    assert json.loads((source_case / "offline-result.json").read_text())["result"] == "PASS"
    work = native.owned_work(args.work)
    work.chmod(0o700)
    assert not (work / "plan.json").exists(), "use a fresh owned cold-boot directory"
    shutil.copyfile(source_work / "manifest.json", work / "manifest.json")
    case = work / "ahci"
    case.mkdir()
    (case / "source.iso").symlink_to(source_case / "source.iso")  # Provenance only; never attached.
    source_disk = args.disk.resolve() if args.disk else source_case / "data.img"
    native.run("cp", "--sparse=always", "--", source_disk, case / "data.img")
    if original.get("partitioned"):
        # Keep the installed UEFI state with its disk. Each cold boot owns its
        # writable pflash copy, including when it continues an earlier boot.
        shutil.copyfile(source_disk.parent / "firmware.fd", case / "firmware.fd")
    plan = dict(original, work=str(work), boot_installed=True, cases=[{
        "bus": "ahci", "source_iso": str(case / "source.iso"),
        "source_iso_sha256": native.sha(case / "source.iso"), "target_initially_zero": False}])
    if args.memory_mib is not None:
        plan["memory_mib"] = args.memory_mib
    native.save(work / "plan.json", plan)
    if args.credentials:
        credential_path = args.credentials.resolve()
    else:
        credential_path = work / "disposable-credentials.json"
        credential_path.write_text(json.dumps({"username": "fsuser", "password": secrets.token_hex(8)}))
        credential_path.chmod(0o600)
    return work, plan, case, credential_path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--install-work", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--disk", type=Path, help="owned disk from an earlier cold-boot session")
    parser.add_argument("--credentials", type=Path, help="reuse the earlier disposable user's private credential file")
    parser.add_argument("--memory-mib", type=int, help="guest RAM; otherwise inherit the verified installation")
    parser.add_argument("--timeout", type=int, default=300)
    args = parser.parse_args()
    assert args.memory_mib is None or args.memory_mib >= 256
    work, plan, case, credential_path = prepare(args)
    credential = json.loads(credential_path.read_text())
    native.launch(work, plan, "ahci")
    try:
        expected = "Mount bound " + ("FAT32" if plan.get("filesystem") == "fat32" else "ext4") + " root OK"

        def login_ready():
            content = native.serial(case)
            assert "Bound root refused" not in content
            return expected in content and "Creating User Process. Process Name: login" in content

        native.wait_for(case, login_ready, args.timeout, "bound root and ordinary login process")
        time.sleep(3)
        before = native.screenshot(case, "ordinary-login")
        if args.credentials is None:
            type_ascii(case, credential["username"])
            native.monitor(case, "sendkey tab")
            time.sleep(0.12)
            type_ascii(case, credential["password"])
            native.monitor(case, "sendkey tab")
            time.sleep(0.12)
        type_ascii(case, credential["password"])
        native.monitor(case, "sendkey ret")

        def desktop_ready():
            content = native.serial(case)
            return (re.search(r"graphics: desktop launch pid=[0-9]+", content) and
                    re.search(r"graphics: dock launch attempt=[0-9]+ pid=[0-9]+", content))

        native.wait_for(case, desktop_ready, args.timeout, "ordinary authenticated desktop and dock")
        time.sleep(5)
        desktop = native.screenshot(case, "authenticated-desktop")
        # The existing dock's Files action launches fmanager through its ordinary
        # desktop-entry path. Coordinates come from the production dock layout.
        native.move_click(case, desktop["width"] * 3 // 16 + 48, 12, 1.0)
        native.wait_for(case, lambda: "Creating User Process. Process Name: fmanager" in native.serial(case),
                        60, "ordinary file manager launch")
        time.sleep(3)
        app = native.screenshot(case, "ordinary-file-manager")
        content = native.serial(case)
        assert "graphics: desktop window startup timed out" not in content
        assert "graphics: dock window startup timed out" not in content
        native.save(work / "gui-result.json", {
            "result": "PASS", "filesystem": plan.get("filesystem", "ext4"), "iso_attached": False,
            "memory_mib": plan.get("memory_mib", 2048),
            "bound_root_verified": True, "first_account_created": args.credentials is None,
            "existing_account_login": args.credentials is not None,
            "desktop_and_dock": True, "ordinary_file_manager_launch": True,
            "kernel_probe": False, "ready_override": False, "host_filesystem_repair": False,
            "login_screen": before, "desktop_screen": desktop, "app_screen": app,
            "termination": "host QMP quit after GUI validation; no guest-shutdown claim"})
        print("PASS disk-only bound root, ordinary login, desktop/dock and file manager:", work, flush=True)
    finally:
        if not (case / "vm-result.json").exists():
            native.monitor(case, "quit")
            deadline = time.monotonic() + 30
            while not (case / "vm-result.json").exists() and time.monotonic() < deadline:
                time.sleep(0.1)
        native.unchanged(plan)


if __name__ == "__main__":
    main()
