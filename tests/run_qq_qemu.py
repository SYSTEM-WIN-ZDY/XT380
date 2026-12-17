#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Launch the packaged QQ shortcut in a disposable guest. Never submit a login."""
import argparse
from functools import partial
import json
import os
from pathlib import Path
import re
import shutil
import tempfile
import time

from run_browser_qemu import ppm_to_png
from run_busyterm_qemu import seed_existing_image
from run_wine_qemu import HOME, ROOT, GuestExt4, boot, build, read_ppm, require_unlocked, seed_desktop
from tools import qq_runtime


QQ_EXEC = "execve process name :qq "


def copy_fresh_image(source, work):
    def check(path):
        with GuestExt4(path) as disk:
            if disk.exists(HOME) or any(disk.exists("/system/config/usereg.dat" + suffix)
                                        for suffix in ("", ".pending", ".commit")):
                raise ValueError("expected a fresh base image without an account registry or test profile")

    check(source)
    image = work / "desktop.img"
    shutil.copyfile(source, image)
    check(image)
    return image


def seed_copy(source, work):
    image = copy_fresh_image(source, work)
    stage = work / "stage"
    (stage / "system/config").mkdir(parents=True)
    (stage / "apps/glibc-host").mkdir(parents=True)
    # Only position the icon. First login must discover the packaged shortcut.
    seed_desktop(stage, "QQ.jlo")
    seed_existing_image(image, stage, work)
    (work / "seed-root.img").unlink()
    with GuestExt4(image) as disk:
        for source_name, target in qq_runtime.FILES.items():
            if disk.read_file("/" + target) != (qq_runtime.RESOURCES / source_name).read_bytes():
                raise AssertionError("wrong desktop entry in guest: " + target)
    return image


def panel_visible(frame, panel):
    # The pinned client opens a 320x460 Wayland window at (32,32) on a
    # 1280x768 desktop. Check its contents, not just the window creation log.
    width, height, rgb = frame
    if (width, height) != (1280, 768):
        return False

    def pixels(left, top, right, bottom):
        for y in range(top, bottom):
            for x in range(left, right):
                i = (y * width + x) * 3
                yield rgb[i:i + 3]

    if panel == "account":
        # White account and password fields, red scarf and blue login button.
        fields = all(min(p) > 245 for y in (205, 255) for p in pixels(115, y, 135, y + 1))
        scarf = sum(r > 185 and g < 70 and b < 70 for r, g, b in pixels(170, 112, 215, 132))
        blue = sum(b > 225 and b - r > 45 for r, g, b in pixels(85, 345, 155, 365))
        return fields and scarf > 90 and blue > 1200

    logo = sum(b > 230 and b - r > 20 for r, g, b in pixels(165, 79, 220, 107))
    if panel == "logo":
        return logo >= 100
    if logo < 100:
        return False
    if panel == "offline":
        silhouette = sum(p == b"\xcc" * 3 for p in pixels(154, 156, 232, 246))
        text = sum(max(p) < 150 for p in pixels(130, 270, 255, 310))
        return silhouette > 3000 and text > 300
    # Three dark finder patterns and a populated matrix distinguish a real
    # scan prompt from the loading animation. Do not decode the login code.
    for x, y in ((102, 187), (248, 187), (102, 334)):
        if sum(max(p) < 110 for p in pixels(x, y, x + 34, y + 34)) < 270:
            return False
    return sum(max(p) < 110 for p in pixels(139, 186, 245, 250)) > 900


def check_serial(serial):
    for marker in ("Cannot map ELF /opt/QQ/qq", "WSOD HALTED", "[frame-failure]"):
        if marker in serial:
            raise AssertionError("guest failure: " + marker)
    # The guest reports a thread name (e.g. pool) or just pid/tid for a
    # page fault. Fail this disposable guest on any unhandled Linux fault
    # after QQ starts. Earlier desktop faults need an explicit QQ name.
    launch = serial.find(QQ_EXEC)
    for fault in re.finditer(r"\[linux-fault\][^\r\n]*", serial):
        line = fault.group()
        if (launch < 0 or fault.start() < launch) and not re.search(r"\btask=qq(?:\s|$)", line):
            continue
        # Both kernel formats put the register dump after the identifying fields.
        raise AssertionError("guest failure: " + line.partition(" rip=")[0])


def exercise(vm, disk, online, timeout, *, metrics):
    # boot() calls us immediately after the one desktop double-click.
    started = time.monotonic()
    deadline = started + timeout
    panel = "scan" if online else "offline"
    raw = vm.runtime / "panel.tmp"
    candidate = None
    while time.monotonic() < deadline:
        serial = vm.healthy()
        check_serial(serial)
        if QQ_EXEC not in serial:
            vm.approve_permission()
        elif "WAYLAND_NATIVE_WINDOW" in serial and "size=320x460 " in serial:
            # Only retain the exact frame checked as a stable, non-QR panel.
            try:
                vm.monitor("screendump " + str(raw))
                frame = read_ppm(raw)
            finally:
                raw.unlink(missing_ok=True)
            now = time.monotonic()
            if now >= deadline:
                break
            if metrics["first_panel_seconds"] is None and panel_visible(frame, "logo"):
                metrics["first_panel_seconds"] = round(now - started, 3)
            if not panel_visible(frame, panel):
                candidate = None
            elif panel == "scan":
                metrics["scan_seconds"] = round(now - started, 3)
                vm.click(150, 455)
                panel = "account"
            elif candidate is None:
                candidate = now
            elif now - candidate >= 2:
                check_serial(vm.healthy())
                metrics["completion_seconds"] = round(candidate - started, 3)
                saved = vm.runtime / ("qq-" + panel + ".ppm")
                saved.write_bytes(f"P6\n{frame[0]} {frame[1]}\n255\n".encode() + frame[2])
                ppm_to_png(saved, saved.with_suffix(".png"))
                return
        time.sleep(1)
    raise AssertionError("timeout waiting for QQ " + panel + " panel")


def finish_run(output, record):
    # Inspect the full log even after a timeout or an unexpected QEMU exit.
    serial = output / "serial.log"
    if serial.exists() or "error" not in record:
        try:
            check_serial(serial.read_text(errors="replace"))
        except (AssertionError, OSError) as error:
            record["error"] = str(error)
    if "error" not in record:
        record["status"] = "PASS"


def run_once(image, output, online, timeout, number):
    record = {"run": number, "status": "FAIL", "first_panel_seconds": None,
              "scan_seconds": None, "completion_seconds": None}
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-qq-test-") as temporary:
            disk = seed_copy(image, Path(temporary))
            boot(disk, output, online, 4, timeout, desktop_test=partial(exercise, metrics=record),
                 command_factory=build.qq_qemu_command, icon_point=(1175, 305),
                 keep_screenshots={"login", "desktop", "qq-account", "qq-offline"})
        if (record["first_panel_seconds"] is None or record["completion_seconds"] is None
                or (online and record["scan_seconds"] is None)):
            raise AssertionError("missing QQ panel measurements")
    except (Exception, SystemExit) as error:
        record["error"] = str(error) or type(error).__name__
    finish_run(output, record)
    return record


def run_all(image, output, online, timeout, runs):
    records = []
    for number in range(1, runs + 1):
        folder = output if runs == 1 else output / f"run-{number:02d}"
        if folder != output:
            folder.mkdir()
        record = run_once(image, folder, online, timeout, number)
        records.append(record)
        if folder != output:
            (folder / "result.json").write_text(json.dumps(record, indent=2) + "\n")
        passed = [item for item in records if item["status"] == "PASS"]
        report = {"status": "PASS" if len(passed) == runs else "FAIL", "online": online,
                  "requested_runs": runs, "successes": len(passed), "runs": records}
        for field in ("first_panel_seconds", "scan_seconds", "completion_seconds"):
            report["slowest_" + field] = max((r[field] for r in passed if r[field] is not None), default=None)
        (output / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"QQ run {number}/{runs}", json.dumps(record), flush=True)
    return report


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / os.environ.get("QQ_IMAGE", "out/qq/XJ380-qq.img"))
    parser.add_argument("--output", type=Path, required=True, help="new directory for screenshots and logs")
    parser.add_argument("--online", action="store_true", help="load the scan prompt, then switch to account login")
    parser.add_argument("--timeout", type=int, default=240)
    parser.add_argument("--runs", type=int, default=1, help="independent cold starts from the same base image")
    args = parser.parse_args()
    if args.runs < 1 or args.timeout < 1:
        parser.error("--runs and --timeout must be positive")
    os.environ["QQ_NETWORK"] = "user" if args.online else "none"
    output = args.output.resolve()
    output.mkdir(parents=True)
    report = run_all(args.image, output, args.online, args.timeout, args.runs)
    if report["status"] != "PASS":
        raise SystemExit(f"QQ cold starts passed {report['successes']}/{args.runs}, see {output / 'result.json'}")
    print(f"PASS: {args.runs} QQ cold start(s), slowest completion {report['slowest_completion_seconds']} s")


if __name__ == "__main__":
    main()
