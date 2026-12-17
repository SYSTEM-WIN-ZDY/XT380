#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a local interactive Win64 desktop and verify its three on-disk results after shutdown."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from run_wine_qemu import HOME, ROOT, GuestExt4, build, require_unlocked, seed_desktop
from tools import wine_runtime as wine
import wine_productivity as apps


def seed(root, cache):
    home = seed_desktop(root, "zip.jlo")
    entries = apps.stage(home, cache)
    layout = struct.pack("<III", 0x49434F4E, 1, len(entries))
    for slot, entry in enumerate(entries, 60):
        name = entry["label"] + ".jlo"
        link = {"Path": HOME + "/" + entry["path"], "Icon": "/system/resources/icon/terminal.png"}
        (home / "desktop" / name).write_text(json.dumps(link))
        layout += struct.pack("<256si", name.encode(), slot)
    (home / "desktop_icons.dat").write_bytes(layout)


def stage(image, cache):
    with tempfile.TemporaryDirectory(prefix="wine-productivity-") as directory:
        root = Path(directory) / "root"
        build.stage_full_system(root, include_linux_compat=True, filesystem="ext4")
        report = wine.stage_desktop(root)
        seed(root, cache)
        subprocess.run([sys.executable, str(build.provider_path("tools/make_disk_image.py")),
                        "--root", str(root), "--image", str(image), "--fs", "ext4",
                        "--size-mib", "3650", "--esp-mib", "64"], check=True)
    return report


def verify(disk):
    # Look inside the named session, not in recent sessions or another profile.
    registry = disk.read_file(HOME + "/wine-data/prefix/user.reg", 16 << 20)
    key = rb"[Software\\SimonTatham\\PuTTY\\Sessions\\xj380demo]"
    session = registry.partition(key)[2].split(b"\n[", 1)[0].splitlines()
    if b'"HostName"="xj380.invalid"' not in session:
        raise ValueError("missing PuTTY session or unexpected host")
    if disk.read_file(HOME + "/hello.txt") != apps.ARCHIVE_TEXT:
        raise ValueError("7-Zip output differs from the ZIP member")
    document = disk.read_file(HOME + "/letter.rtf", 1 << 20)
    if not document.startswith(b"{\\rtf1") or not all(s in document for s in (
            b"XJ380 Desktop Notes", b"The quick brown fox jumps over the lazy dog.", b"0123456789")):
        raise ValueError("FocusWriter document was not saved intact")
    return {"status": "PASS", "archive_bytes": len(apps.ARCHIVE_TEXT), "session": "xj380demo",
            "rtf_bytes": len(document)}


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new test directory or prior run for --verify")
    parser.add_argument("--cache", type=Path, default=ROOT / "out/wine/m4/apps")
    parser.add_argument("--verify", action="store_true", help="only read the stopped test disk")
    args = parser.parse_args()
    output = args.output.resolve()
    image = output / "test.img"
    if not args.verify:
        output.mkdir(mode=0o700, parents=True)
        inputs = stage(image, args.cache)
        (output / "inputs.json").write_text(json.dumps(inputs, indent=2) + "\n")
        print("Sign in with wine123. Follow the three desktop checks in docs/WINE.md, then shut down.", flush=True)
        subprocess.run(build.wine_qemu_command(image, output / "serial.log"), cwd=ROOT, check=True)
    with GuestExt4(image) as disk:
        result = verify(disk)
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
