#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise upstream portable Win64 applications in a disposable XJ380 guest."""
import argparse
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zipfile

from run_wine_qemu import HOME, ROOT, GuestExt4, boot, build, read_ppm, require_unlocked, seed_desktop
from tools import wine_runtime as wine

# Inputs belong only to the isolated check. Do not redistribute them in the installer.
PACKAGES = (
    ("npp.zip", "Editor", "notepad++.exe", "cbcefa34677e10fe6dd19802f7d6b3b9860cd6de62afeaae7680e09c51b47779"),
    ("sumatra.zip", "Reader", "SumatraPDF-3.6.1-64.exe", "98b33a518d42986856d225064b0cd2d3643ecf78cbf84ab873d26cc51877a544"),
)


def unpack(archive, destination, digest):
    if archive.is_symlink() or not archive.is_file() or archive.stat().st_size > 32 << 20:
        raise ValueError(f"missing or invalid portable test archive: {archive}")
    data = archive.read_bytes()
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"portable test archive checksum mismatch: {archive}")
    with zipfile.ZipFile(io.BytesIO(data)) as bundle:
        if len(bundle.filelist) > 512 or sum(x.file_size for x in bundle.filelist) > 100 << 20:
            raise ValueError("oversized portable test archive")
        for entry in bundle.filelist:
            name = PurePosixPath(entry.filename)
            if name.is_absolute() or ".." in name.parts or "\\" in entry.filename:
                raise ValueError("unsafe path in portable test archive")
            if not entry.is_dir():
                target = destination / name
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open("xb") as stream:
                    stream.write(bundle.read(entry))


def sample_pdf():
    # A different solid color on each page lets the check recognize actual
    # document rendering and navigation without a font rasterizer or OCR.
    objects = [b"<< /Type /Catalog /Pages 2 0 R >>",
               b"<< /Type /Pages /Count 2 /Kids [3 0 R 5 0 R] >>"]
    for index, color in enumerate(("0.1 0.3 0.8", "0.9 0.4 0.1"), 1):
        data = (f"{color} rg 24 24 432 192 re f 1 1 1 rg BT /F1 26 Tf 55 131 Td "
                f"(XJ380  /  Wine) Tj 0 -45 Td (Document page {index}) Tj ET\n").encode()
        objects.append((f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 480 240] /Resources "
                        f"<< /Font << /F1 7 0 R >> >> /Contents {index * 2 + 2} 0 R >>").encode())
        objects.append(f"<< /Length {len(data)} >>\nstream\n".encode() + data + b"endstream")
    objects.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    pdf = b"%PDF-1.4\n"
    offsets = []
    for number, obj in enumerate(objects, 1):
        offsets.append(len(pdf))
        pdf += f"{number} 0 obj\n".encode() + obj + b"\nendobj\n"
    start = len(pdf)
    pdf += b"xref\n0 8\n0000000000 65535 f \n"
    pdf += b"".join(f"{offset:010} 00000 n \n".encode() for offset in offsets)
    return pdf + f"trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n{start}\n%%EOF\n".encode()


def seed(root, cache):
    home = seed_desktop(root, "Editor.jlo")
    layout = struct.pack("<III", 0x49434f4e, 1, len(PACKAGES))
    for slot, (archive, label, executable, digest) in enumerate(PACKAGES, 62):
        folder = home / label
        folder.mkdir()
        unpack(cache / archive, folder, digest)
        if not (folder / executable).is_file():
            raise ValueError("missing portable application: " + executable)
        link = {"Path": f"{HOME}/{label}/{executable}", "Icon": "/system/resources/icon/terminal.png"}
        name = label + ".jlo"
        (home / "desktop" / name).write_text(json.dumps(link))
        layout += struct.pack("<256si", name.encode(), slot)
    (home / "desktop_icons.dat").write_bytes(layout)
    (home / "code.py").write_bytes(b'print("XJ380 on Wine")\r\n')
    (home / "pages.pdf").write_bytes(sample_pdf())


def stage(stage, image, cache):
    build.stage_full_system(stage, include_linux_compat=True, filesystem="ext4")
    report = wine.stage_desktop(stage)
    seed(stage, cache)
    subprocess.run([sys.executable, str(build.provider_path("tools/make_disk_image.py")), "--root", str(stage),
                    "--image", str(image), "--fs", "ext4", "--size-mib", "3650", "--esp-mib", "64"], check=True)
    return report


def document_region(pixels, width, color):
    # Require a broad, solid area of the exact PDF fill color. The wallpaper
    # can contain isolated matches. Locate the first full scanline for input.
    row = color * 160
    start = pixels.find(row)
    while start >= 0 and start % 3:
        start = pixels.find(row, start + 1)
    if start < 0 or pixels.count(color) < 40000:
        return None
    return (start // 3 % width, start // 3 // width)


def edited(token):
    return b'print("XJ380 on Wine")\r\n\r\nclass Demo: pass  # ' + token.encode()


def type_filename(vm, path):
    # The common file dialog can still be enumerating the directory when its
    # first frame arrives. Leave time for each USB key release and repaint.
    vm.key("ctrl-a")
    keys = {":": "shift-semicolon", "\\": "backslash", ".": "dot"}
    for character in path:
        time.sleep(.22)
        vm.key(keys.get(character, character))
    time.sleep(.7)
    vm.key("ret")


def exercise(vm, disk, token, timeout):
    deadline = time.monotonic() + timeout
    # A monitor acknowledgement does not mean the guest has consumed the
    # USB motion reports, especially while it is starting another Wine process.
    vm.mouse_event_pause = .035
    vm.mouse_settle_pause = .6

    def click(x, y, double=False):
        for attempt in range(3):
            previous = len(vm.serial())
            vm.click(x, y, double=double)
            time.sleep(.8)
            positions = re.findall(r"mouse: click release pos=(\d+),(\d+)", vm.healthy()[previous:])
            if any(abs(int(a) - x) < 4 and abs(int(b) - y) < 4 for a, b in positions):
                return
        raise AssertionError(f"guest did not receive a click at {x},{y}")

    def wait_for(label, predicate, permissions=False):
        next_check = 0
        while time.monotonic() < deadline:
            serial = vm.healthy()
            if "WSOD HALTED" in serial:
                raise AssertionError("kernel WSOD")
            found = predicate(serial)
            if found:
                return found
            if permissions and time.monotonic() >= next_check:
                vm.approve_permission()
                next_check = time.monotonic() + 5
            time.sleep(.6)
        raise AssertionError("timeout waiting for " + label)

    def window(index, size):
        _, label, executable, _ = PACKAGES[index]
        path = f"argv[4]={HOME}/{label}/{executable}"
        wait_for(label, lambda log: path in log and "size=" + size + " " in log.split(path, 1)[1], True)
        time.sleep(3)
        vm.screenshot(label.lower())

    def open_file(name, size, label):
        before = len(vm.serial())
        vm.key("ctrl-o")
        pattern = r"WAYLAND_FRAME surface=(\d+) size=" + size + " "
        dialog = wait_for(label, lambda log: re.search(pattern, log[before:]))[1]
        time.sleep(5)
        vm.screenshot(label)
        # The reader starts in Documents while Notepad++ starts in HOME.
        path = ("z:" + HOME.replace("/", "\\") + "\\" + name) if label == "reader-open" else name
        closed = "WAYLAND_WINDOW_FRAMES surface=" + dialog + " "
        for attempt in range(3):
            start = len(vm.serial())
            type_filename(vm, path)
            # Wine's "Path does not exist" box leaves the Open dialog alive.
            # Do not treat its dismissal as a successful document load.
            outcome = wait_for(name, lambda log: "closed" if closed in log[start:] else
                               re.search(r"WAYLAND_FRAME surface=(\d+) size=167x82 ", log[start:]))
            if outcome == "closed":
                break
            vm.screenshot(f"{label}-path-error-{attempt + 1}")
            vm.key("esc")
            dismissed = "WAYLAND_WINDOW_FRAMES surface=" + outcome[1] + " "
            wait_for("path error dismissal", lambda log: dismissed in log[start:])
            time.sleep(1)
        else:
            raise AssertionError(f"could not open {path}")
        time.sleep(2)

    window(0, "1016x666")
    open_file("code.py", "660x488", "editor-open")
    click(250, 193)
    vm.key("ctrl-end")
    vm.key("ret")
    # This pinned editor opens a completion list on 'c'. Do not refocus the
    # editor between the popup's first frame and the rest of the keyword.
    start = len(vm.serial())
    vm.key("c")
    wait_for("Python completions", lambda log: "size=204x171 " in log[start:])
    vm.text("lass")
    time.sleep(.6)
    vm.screenshot("completion")
    vm.key("esc")
    vm.text(" Demo")
    vm.key("shift-semicolon")
    vm.text(" pass")
    vm.key("esc")
    vm.text("  ")
    vm.key("shift-3")
    vm.key("spc")
    vm.text(token)
    vm.key("ctrl-s")
    wait_for("saved code.py", lambda _: disk.contains(HOME + "/code.py", edited(token)))
    vm.screenshot("saved")

    # Keep both applications open in the same per-user Wine session.
    click(1175, 397, double=True)
    window(1, "585x734")
    open_file("pages.pdf", "557x360", "reader-open")
    blue, orange = bytes.fromhex("194ccc"), bytes.fromhex("e56619")

    def page(name, color, other=None):
        def matches(_):
            width, height, pixels = read_ppm(vm.screenshot(name))
            if (width, height) != (1280, 768) or (other and document_region(pixels, width, other)):
                return None
            return document_region(pixels, width, color)
        return wait_for(name, matches)

    x, y = page("document", blue)
    # The default 585x734 client can fit both short pages. Use its native
    # maximize button and fit width, so Home/End must change the actual pixels.
    click(x + 506, y - 140)
    time.sleep(2)
    vm.key("ctrl-2")
    vm.key("home")
    page("first", blue, orange)
    vm.key("end")
    page("last", orange, blue)
    vm.key("home")
    page("back", blue, orange)


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", required=True, type=Path, help="directory with npp.zip and sumatra.zip")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=1)
    parser.add_argument("--timeout", type=int, default=1200)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    image = output / "test.img"
    token = str(100000 + uuid.uuid4().int % 900000)
    result = {"status": "FAIL", "cpus": args.cpus, "token": token, "packages": dict(
        (executable, digest) for _, _, executable, digest in PACKAGES)}
    try:
        with tempfile.TemporaryDirectory(prefix="wine-apps-") as tmp:
            result["inputs"] = stage(Path(tmp) / "root", image, args.cache)
        boot(image, output, token, args.cpus, args.timeout, desktop_test=exercise)
        with GuestExt4(image) as disk:
            text = disk.read_file(HOME + "/code.py")
            (output / "saved.txt").write_bytes(text)
            if text != edited(token):
                raise AssertionError("saved document did not match the requested edit")
        result["status"] = "PASS"
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
