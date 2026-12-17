# SPDX-License-Identifier: Apache-2.0
"""Boot public hybrid images with production EFI/kernel on disposable clones.

This is a boot check, stopped by the host after reaching the user entry. It does
not claim a clean guest shutdown; the dedicated root tests verify that behavior.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from run_bound_root_qemu import ROOT, clone, sha_range


def boot(image, entry, bus, work):
    case = work / bus
    case.mkdir()
    disk = case / "system.img"
    clone(image, disk)
    serial = case / "serial.log"
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", "2048", "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-nic", "none",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback"]
    if bus == "ahci":
        command += ["-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    else:
        command += ["-device", "nvme,drive=system,serial=XJ380-PUBLIC-SMOKE,bootindex=0"]
    (case / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    marker = "Creating User Process. Process Name: " + entry
    with (case / "qemu.log").open("w") as output:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=output, stderr=output, text=True,
                                   cwd=ROOT, env=dict(os.environ, TMPDIR=str(case)))
        started = time.monotonic()
        entered = False
        try:
            while process.poll() is None and time.monotonic() - started < 150:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                assert "Page fault virtual address (cr2)" not in content, content[-12000:]
                assert "Bound ext4 root refused" not in content, content[-12000:]
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if marker in content:
                    assert "Bound root descriptor and ESP kernel verified." in content
                    assert "Mount bound ext4 root OK" in content
                    break
                time.sleep(0.15)
            else:
                raise AssertionError("public image did not reach its user entry: " + str(serial))
            process.stdin.write("quit\n")
            process.stdin.flush()
            process.wait(timeout=10)
            assert process.returncode == 0
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    print(bus, "production EFI/root/user entry PASS", flush=True)
    return {"bus": bus, "root_mount": True, "user_entry": marker, "test_hooks": False,
            "stopped_via_host_quit": True, "clean_shutdown_claim": False, "serial": str(serial)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--entry", choices=("login", "shell"), required=True)
    parser.add_argument("--buses", nargs="+", choices=("ahci", "nvme"), default=("ahci", "nvme"))
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    original = sha_range(image)
    work = Path(tempfile.mkdtemp(prefix="xj380-public-root-smoke-"))
    print("Public production boot smoke workspace:", work, flush=True)
    try:
        results = [boot(image, args.entry, bus, work) for bus in args.buses]
    finally:
        assert sha_range(image) == original, "public source image changed"
    (work / "results.json").write_text(json.dumps({"result": "PASS", "image": str(image),
        "source_sha256": original, "cases": results}, indent=2) + "\n")


if __name__ == "__main__":
    main()
