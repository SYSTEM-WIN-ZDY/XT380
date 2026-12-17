#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot the production ISO as a VMware UEFI CD/DVD in a fresh, isolated VM.

Only this runner's new VM and sparse target are started/stopped. The host stops
the VM after native installer GUI entry; guest shutdown/install is not claimed.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]


def windows(path):
    path = str(path.resolve())
    assert re.match(r"^/mnt/[a-z]/", path), "VMware inputs must be on a Windows drive"
    return path[5].upper() + ":/" + path[7:]


def digest(path):
    value = hashlib.sha256()
    try:
        with path.open("rb") as stream:
            while data := stream.read(1 << 20):
                value.update(data)
        return value.hexdigest()
    except OSError as error:
        if error.errno != 12:
            raise
        # WSL's mounted Windows drive can reject buffered reads with ENOMEM
        # despite reclaimable guest RAM. Hash the same file through Windows.
        literal = "'" + windows(path).replace("'", "''") + "'"
        result = subprocess.check_output([
            "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe", "-NoProfile", "-NonInteractive",
            "-Command", "(Get-FileHash -LiteralPath " + literal + " -Algorithm SHA256).Hash"], text=True).strip().lower()
        assert re.fullmatch(r"[0-9a-f]{64}", result)
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iso", type=Path, default=ROOT / "XJ380-installer.iso")
    parser.add_argument("--vmrun", default="/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe")
    parser.add_argument("--timeout", type=int, default=180)
    args = parser.parse_args()
    iso = args.iso.resolve(strict=True)
    work = Path(tempfile.mkdtemp(prefix="installer-vmware-", dir=ROOT / "out"))
    print("VMware optical evidence:", work, flush=True)
    subprocess.run(["qemu-img", "create", "-f", "vmdk", "-o", "subformat=monolithicSparse",
                    str(work / "target.vmdk"), "8G"], check=True)
    values = {".encoding": "UTF-8", "config.version": "8", "virtualHW.version": "20",
              "displayName": "XJ380 installer optical regression", "guestOS": "other-64",
              "firmware": "efi", "uefi.secureBoot.enabled": "FALSE", "memsize": "2048",
              "numvcpus": "2", "uuid.action": "create", "nvram": "installer.nvram",
              # The native kernel uses HPET for early controller deadlines.
              "hpet0.present": "TRUE",
              "mks.enable3d": "FALSE", "svga.autodetect": "TRUE", "svga.present": "TRUE",
              "floppy0.present": "FALSE", "ethernet0.present": "FALSE", "sound.present": "FALSE",
              "usb.present": "FALSE", "ehci.present": "FALSE", "usb_xhci.present": "FALSE",
              "sata0.present": "TRUE", "sata0:0.present": "TRUE", "sata0:0.deviceType": "cdrom-image",
              "sata0:0.fileName": windows(iso), "sata0:0.startConnected": "TRUE",
              "sata0:1.present": "TRUE", "sata0:1.fileName": "target.vmdk",
              "serial0.present": "TRUE", "serial0.fileType": "file",
              "serial0.fileName": windows(work / "serial.log"), "serial0.append": "FALSE"}
    vmx = work / "installer.vmx"
    vmx.write_text("\n".join(key + ' = "' + value + '"' for key, value in values.items()) + "\n")
    vmrun = [args.vmrun, "-T", "ws"]
    before = digest(iso)
    started = False
    report = {"iso": str(iso), "iso_sha256": before, "pass": False, "work": str(work)}
    try:
        result = subprocess.run(vmrun + ["start", windows(vmx), "nogui"], capture_output=True, timeout=60)
        (work / "start.log").write_bytes(result.stdout + result.stderr)
        assert result.returncode == 0, (result.stdout + result.stderr).decode(errors="replace")
        started = True
        deadline = time.monotonic() + args.timeout
        next_update = time.monotonic() + 20
        while time.monotonic() < deadline:
            serial = work / "serial.log"
            content = serial.read_text(errors="replace") if serial.exists() else ""
            if "no system-root fallback" in content or "Page fault virtual address" in content:
                raise AssertionError(content[-6000:])
            if ("installer: root publication result=0" in content and
                    re.search(r"installer: native user launch result=[1-9]\d*", content) and
                    re.search(r"graphics: installer launch result=[1-9]\d*", content)):
                time.sleep(2)
                screen = work / "installer-ready.png"
                captured = subprocess.run(vmrun + ["captureScreen", windows(vmx), windows(screen)],
                                          capture_output=True, timeout=30)
                (work / "capture.log").write_bytes(captured.stdout + captured.stderr)
                report.update(native_gui_entered=True,
                              screenshot=str(screen) if screen.exists() else None,
                              screenshot_exit=captured.returncode)
                report["pass"] = True
                break
            if time.monotonic() >= next_update:
                print("VMware waiting for native installer GUI", flush=True)
                next_update += 20
            time.sleep(0.25)
        else:
            raise AssertionError("VMware GUI entry timeout: " + content[-6000:])
    finally:
        if started:
            subprocess.run(vmrun + ["stop", windows(vmx), "hard"], check=True, timeout=60)
        report["source_iso_unchanged"] = digest(iso) == before
        report["termination"] = "host stop after GUI check"
        (work / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    assert report["pass"] and report["source_iso_unchanged"]
    print("VMware UEFI optical native installer GUI PASS:", work / "results.json", flush=True)


if __name__ == "__main__":
    main()
