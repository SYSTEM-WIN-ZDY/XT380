#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Double-click the installed Notepad.exe in XJ380 and verify two edits on ext4."""
import argparse
import json
from pathlib import Path
import re
import shutil
import tempfile
import time
import uuid

from run_busyterm_qemu import seed_existing_image
from run_wine_qemu import HOME, ROOT, GuestExt4, boot, build, read_ppm, require_unlocked, seed_desktop
from tools import wine_runtime as wine

DOCUMENT = HOME + "/note.txt"
INITIAL = b"Replace this line\r\n"


def seed(root):
    # Use the image's Windows.jlo and directory contents, without a test launcher.
    home = seed_desktop(root, "Windows.jlo")
    (home / "note.txt").write_bytes(INITIAL)


def clone_complete_image(source, image, work):
    """Exercise the packaged desktop as-is. Only seed the disposable clone."""
    with source.open("rb") as original, image.open("xb") as clone:
        shutil.copyfileobj(original, clone, length=4 << 20)
    stage = work / "stage"
    (stage / "system/config").mkdir(parents=True)
    # The shared account seeder also accepts optional BusyTerm probe files.
    (stage / "apps/glibc-host").mkdir(parents=True)
    seed(stage)
    seed_existing_image(image, stage, work)
    with GuestExt4(image) as disk:
        if disk.read_file(DOCUMENT) != INITIAL:
            raise AssertionError("missing test document in complete disk clone")
        if json.loads(disk.read_file("/system/resources/shortcuts/Windows.jlo"))["Path"] != "/apps/Windows":
            raise AssertionError("missing Windows folder in complete image")
        if not disk.read_file("/apps/Windows/Notepad.exe", 32 << 20).startswith(b"MZ"):
            raise AssertionError("missing Notepad in complete image")


def launch_evidence(serial):
    remaining = serial
    for step in ("Process Name: fmanager", "fpath=/apps/system/linux-gui/linux-gui.elf",
                 "argv[3]=/usr/bin/xj380-wine", "argv[4]=/apps/Windows/Notepad.exe",
                 "X11_NATIVE_READY", "execve process name :wine64 "):
        if step not in remaining:
            raise AssertionError("missing launch step " + step)
        remaining = remaining.split(step, 1)[1]


def open_dialog_ready(frame):
    # Wine can present several black or partially drawn frames before the
    # common dialog accepts input. Its position changes as windows are opened.
    # Look for the default Open button outline and the adjacent file name field.
    width, height, pixels = frame
    if (width, height) != (1280, 768):
        return False
    border = bytes((48, 150, 250)) * 75
    start = pixels.find(border)
    while start >= 0:
        if start // 3 % width >= 270 and pixels.startswith(border, start + 22 * width * 3):
            field = start + 3 * (11 * width - 170)
            if pixels[field:field + 240] == b"\xff" * 240:
                return True
        start = pixels.find(border, start + 3)
    return False


def exercise(vm, disk, token, timeout):
    deadline = time.monotonic() + timeout

    def wait_for(predicate, label, permissions=False):
        next_check = 0
        while time.monotonic() < deadline:
            serial = vm.healthy()
            if "WSOD HALTED" in serial:
                raise AssertionError("kernel WSOD")
            if predicate(serial):
                return
            if permissions and time.monotonic() >= next_check:
                vm.approve_permission()
                next_check = time.monotonic() + 6
            time.sleep(.5)
        raise AssertionError("timeout waiting for " + label)

    wait_for(lambda s: "Process Name: fmanager" in s, "file manager", True)
    # First native window, default 1280x768 desktop. Wait for the name in
    # the first list row. A blank window is too early to accept a double click.
    def row_ready(_):
        width, height, rgb = read_ppm(vm.screenshot("file-manager"))
        if (width, height) != (1280, 768):
            return False
        def pixel(x, y):
            return rgb[(y * width + x) * 3:(y * width + x + 1) * 3]
        return (pixel(344, 215) == b"\xff" * 3 and
                sum(max(pixel(x, y)) < 130 for x in range(203, 282) for y in range(207, 222)) > 45)

    wait_for(row_ready, "Notepad.exe in file manager", True)
    offset = len(vm.serial())
    vm.click(265, 214, double=True)
    # Exclude time spent approving the launcher's access prompt. These are
    # host observations sampled from the serial stream, not guest CPU time.
    wait_for(lambda s: re.search(r"execve process name :wine(?:server)?64 ", s[offset:]), "Wine startup", True)
    started = time.monotonic()
    wait_for(lambda s: "size=721x512 " in s[offset:], "Notepad window", True)
    startup = round(time.monotonic() - started, 3)
    launch_evidence(vm.serial())
    time.sleep(2)
    vm.screenshot("notepad")

    def open_document(index):
        # Observe a *new* Wine common dialog, even if the surface ID is reused.
        offset = len(vm.serial())
        vm.key("ctrl-o")
        pattern = r"WAYLAND_FRAME surface=(\d+) size=557x384 "
        wait_for(lambda s: re.search(pattern, s[offset:]), "Open dialog")
        dialog = re.search(pattern, vm.serial()[offset:])[1]
        wait_for(lambda _: open_dialog_ready(read_ppm(vm.screenshot("open-" + index))), "painted Open dialog")
        vm.key("ctrl-a")
        vm.text("z")
        vm.key("shift-semicolon")
        for part in DOCUMENT.split("/")[1:]:
            vm.key("backslash")
            vm.text(part)
        vm.key("ret")
        wait_for(lambda s: "WAYLAND_WINDOW_FRAMES surface=" + dialog + " " in s[offset:], "closing Open dialog")
        time.sleep(1)
        vm.screenshot("loaded-" + index)
        vm.click(230, 155)

    def saved(expected, label):
        wait_for(lambda _: disk.contains(DOCUMENT, expected), label)
        if disk.read_file(DOCUMENT) != expected:
            raise AssertionError("unexpected saved text in " + label)
        vm.screenshot(label)

    open_document("first")
    vm.key("ctrl-a")
    vm.text(token)
    vm.key("ctrl-s")
    saved(token.encode(), "saved")
    vm.key("ctrl-n")
    time.sleep(1)
    vm.screenshot("new")
    open_document("again")
    vm.key("end")
    vm.text(" ok")
    vm.key("ctrl-s")
    saved((token + " ok").encode(), "reopened")
    return startup


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--base-image", type=Path, help="test a copy of an ext4 complete image from this build")
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--timeout", type=int, default=1800)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    token = "Wine " + uuid.uuid4().hex[:10]
    image = output / "test.img"
    result = {"status": "FAIL", "cpus": args.cpus, "token": token}
    try:
        with tempfile.TemporaryDirectory(prefix="wine-gui-") as tmp:
            if args.base_image:
                clone_complete_image(args.base_image, image, Path(tmp))
                result["inputs"] = {"base_image": str(args.base_image.resolve())}
            else:
                root = Path(tmp) / "stage"
                result["inputs"] = wine.stage_system(root, build.stage_full_system)
                seed(root)
                wine.build_disk(root, image)
        result["wine_to_window_seconds"] = boot(image, output, token, args.cpus, args.timeout, desktop_test=exercise)
        with GuestExt4(image) as disk:
            saved = disk.read_file(DOCUMENT)
            (output / "note.txt").write_bytes(saved)
            if saved != (token + " ok").encode():
                raise AssertionError("saved document missing after QEMU stopped")
        result["status"] = "PASS"
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
