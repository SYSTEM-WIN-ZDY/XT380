#!/usr/bin/env python3
"""Boot a second XJ380 using an unmodified Linux QEMU in an isolated XJ380 desktop."""
import argparse
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time
import uuid

from guest_ext4 import GuestExt4
import nested_qemu_guest as guest
from run_browser_qemu import ppm_to_png, read_ppm
from run_wine_qemu import HOME, ROOT, boot, build, require_unlocked, seed_desktop
from tools import qemu_runtime, terminal_runtime, x11_runtime


STAGES = ("version", "accel", "machine", "tcg", "boot")
MILESTONES = ("Bound root descriptor and ESP kernel verified.", "Mount bound ext4 root OK", guest.LOGIN)
FAILURES = ("Page fault virtual address (cr2)", "Kernel Panic", "WSOD HALTED", "Bound ext4 root refused",
            "ROOT_BINDING_INVALID", "ROOT_KERNEL_MISMATCH")


def stage_images(output, token, mode):
    # Freeze the inner disk before adding QEMU, the second disk or any startup
    # script to the outer root. Both GPTs and their boot bindings are independent.
    with tempfile.TemporaryDirectory(dir=output, prefix="build-") as tmp:
        work = Path(tmp)
        root = work / "stage"
        build.stage_full_system(root, include_linux_compat=False)
        inner = work / "inner.img"
        gui = mode in ("gui", "demo")
        icon = "QEMU.jlo" if gui else "busyterm.jlo"
        if mode in ("desktop", "gui"):
            home = seed_desktop(root, icon)
        if mode in ("boot", "desktop", "gui", "demo"):
            build.build_desktop_disk_image(root, inner)
        if mode not in ("desktop", "gui"):
            home = seed_desktop(root, icon)
        if mode == "demo":
            launcher = home / "start-qemu.sh"
            launcher.write_text(guest.demo_launcher())
            launcher.chmod(0o755)
        else:
            guest.prepare(home, token, mode)
        target = "/apps/busyterm/busyterm.elf"
        if gui:
            lock = x11_runtime.load_lock()
            x11_runtime.stage(root, x11_runtime.CACHE, lock)
            x11_runtime.verify(root, x11_runtime.CACHE, lock)
            target = HOME + "/start-qemu.sh"
        (home / "desktop" / icon).write_text(json.dumps({
            "Path": target, "Icon": "/system/resources/icon/terminal.png"}))
        qemu_runtime.stage(root, gui=gui)
        info = qemu_runtime.validate(root, gui=gui)
        shutil.copyfile(root / qemu_runtime.MANIFEST, output / "runtime.json")
        info["kernel_sha256"] = terminal_runtime.digest(root / "system/kernel.krl")
        if inner.exists():
            info["inner_sha256"] = terminal_runtime.digest(inner)
            inner.rename(home / "inner.img")
        build.build_desktop_disk_image(root, output / "outer.img")
        return info


def read_live(disk, name):
    # The outer kernel may still be publishing extents while the VM runs.
    try:
        return disk.read_file(HOME + "/" + name, 2 * 1024 * 1024).decode(errors="replace")
    except (KeyError, ValueError, OSError, struct.error):
        return ""


def resize_sdl(vm):
    # The outer desktop initially gives SDL a 640x480 client at (44, 59).
    # Exercise real edge drags while the display is updating. Aim for 960x576.
    # Xwayland can capture the pointer before the second drag.
    for x, y, dx, dy in ((688, 543, 0, 6), (688, 335, 20, 0)):
        vm.click(x, y)
        vm.monitor("mouse_button 1")
        time.sleep(.3)
        for _ in range(16):
            vm.monitor(f"mouse_move {dx} {dy}")
            time.sleep(.1)
        vm.monitor("mouse_button 0")
        time.sleep(1)


def observe(vm, disk, token, timeout, *, gui=False):
    if not gui:
        vm.wait_shell("busyterm: bash ready", 1, False)
    start = time.monotonic()
    next_check, last = 0, None
    captured = set()
    while True:
        if "WSOD HALTED" in vm.healthy():
            raise AssertionError("outer guest WSOD")
        phase = read_live(disk, "progress.txt").strip()
        if phase == "boot":
            serial = read_live(disk, "inner-serial.log")
            if gui and "resize" not in captured and "Mount bound ext4 root OK" in serial:
                resize_sdl(vm)
                vm.screenshot("nested-boot")
                captured.add("resize")
            for failure in FAILURES:
                if failure in serial:
                    raise AssertionError("inner guest: " + failure)
            for marker in (*MILESTONES, "graphics: desktop launch", "graphics: dock launch"):
                if marker in serial:
                    phase = marker
        if phase and phase != last:
            print(f"{time.monotonic() - start:.1f}s  {phase}", flush=True)
            last = phase
        if gui:
            for frame in ("login", "desktop"):
                if frame in captured or read_live(disk, "login.ready") != token + "\n":
                    continue
                try:
                    picture = disk.read_file(HOME + "/" + frame + ".ppm", 4 * 1024 * 1024)
                except (KeyError, ValueError, OSError, struct.error):
                    continue
                if len(picture) >= 1280 * 768 * 3:
                    time.sleep(1)
                    vm.screenshot("nested-" + frame)
                    captured.add(frame)
                    if frame == "login":
                        # Exercise the actual SDL keyboard path through Xwayland.
                        # The inner HMP monitor does not inject input in GUI mode.
                        for key in [*"wine123", "ret"]:
                            vm.key(key)
                            time.sleep(.65)
        if read_live(disk, "done.txt") == guest.done_marker(token) + "\n":
            return
        if time.monotonic() - start >= timeout:
            raise AssertionError("nested QEMU timed out at " + (last or "shell startup"))
        if not phase and time.monotonic() >= next_check:
            vm.approve_permission()
            next_check = time.monotonic() + 8
        time.sleep(1)


def collect(image, output):
    names = ["login.ready", "progress.txt", "done.txt", "tcg.log", "inner-serial.log", "monitor.stderr", "login.ppm", "desktop.ppm"]
    names.extend(f"{stage}.{ext}" for stage in STAGES for ext in ("txt", "stderr", "status"))
    with GuestExt4(image) as disk:
        for name in names:
            try:
                data = disk.read_file(HOME + "/" + name, 16 * 1024 * 1024)
            except KeyError:
                continue
            (output / name).write_bytes(data)
            if name.endswith(".stderr") and data:
                print(name, data[:1200].decode(errors="replace"), flush=True)


def verify_frame(output, name, first_boot=False):
    source = output / (name + ".ppm")
    width, height, pixels = read_ppm(source)
    ppm_to_png(source, source.with_suffix(".png"))
    if (width, height) != (1280, 768):
        raise AssertionError(f"unexpected inner resolution {width}x{height}")

    def rgb(x, y):
        offset = (y * width + x) * 3
        return pixels[offset:offset + 3]

    if name == "login":
        # Fresh images have three stacked account controls. The seeded desktop
        # test instead starts at the normal single password control.
        points = [(300, y) for y in (150, 200, 250)] if first_boot else [(155, 182), (380, 182)]
        if not all(min(rgb(x, y)) > 210 for x, y in points) or max(rgb(15, 15)) > 100:
            raise AssertionError("inner login form is not visible")
    elif len(set(pixels[::31])) < 32 or not all(rgb(x, 400)[2] > 100 for x in (200, 500, 750)):
        raise AssertionError("empty inner desktop")


def verify_window(output):
    """Require the two *outer* screenshots to show the corresponding inner frames."""
    serial = (output / "serial.log").read_text(errors="replace")
    for marker in ("X11_NATIVE_READY", "execve process name :qemu-system-x86_64", "WAYLAND_NATIVE_WINDOW"):
        if marker not in serial:
            raise AssertionError("outer display missing " + marker)
    frames = []
    for name in ("login", "desktop"):
        width, height, outer = read_ppm(output / f"nested-{name}.ppm")
        if (width, height) != (1280, 768):
            raise AssertionError("unexpected outer resolution")
        _, _, inner = read_ppm(output / "inner" / (name + ".ppm"))
        frames.append((outer, inner))

    # SDL keeps the aspect ratio and centers its output inside the client.
    # Allow partial drags, but require both frames to fit the same rectangle.
    # A sparse grid tolerates the cursor, the clock and diagnostic overlay.
    points = [(x, y) for y in range(30, 740, 61) for x in range(32, 1250, 67)]

    def matches(outer, inner, w, h):
        scale = min(w / width, h / height)
        left, top = 44 + (w - width * scale) / 2, 59 + (h - height * scale) / 2
        count = 0
        for x, y in points:
            i = (y * width + x) * 3
            j = (int(top + y * scale) * width + int(left + x * scale)) * 3
            if all(abs(outer[j + k] - inner[i + k]) < 18 for k in range(3)):
                count += 1
        return count >= len(points) * .85

    for w in range(960, 639, -20):
        for h in range(576, 479, -6):
            if all(matches(outer, inner, w, h) for outer, inner in frames):
                return
    raise AssertionError("outer SDL window did not show both inner login and desktop")


def verify(output, token, mode):
    def read(name):
        return (output / name).read_text(errors="replace")

    if read("done.txt") != guest.done_marker(token) + "\n":
        raise AssertionError("missing or stale outer completion marker")
    for stage in STAGES:
        expected = guest.TCG_EXIT if stage == "tcg" else 0
        if read(stage + ".status") != f"{expected}\n":
            raise AssertionError(stage + " failed: " + read(stage + ".stderr")[:512])
        if stage == "version" and not read("version.txt").startswith("QEMU emulator version "):
            raise AssertionError("missing Linux QEMU version")
        if stage == "accel" and "tcg" not in read("accel.txt").splitlines():
            raise AssertionError("TCG not listed")
        if stage == "machine":
            if not re.search(r"^q35\s", read("machine.txt"), re.M):
                raise AssertionError("q35 not listed")
            if mode == "version":
                break
        if stage == "tcg":
            if read("tcg.log") != guest.tcg_marker(token) + "\n":
                raise AssertionError("unexpected firmware output")
            if mode == "tcg":
                break
        if stage == "boot":
            serial = read("inner-serial.log")
            if any(marker in serial for marker in FAILURES):
                raise AssertionError("inner boot failed")
            offset = 0
            for marker in MILESTONES:
                index = serial.find(marker, offset)
                if index < 0:
                    raise AssertionError("missing inner boot milestone: " + marker)
                offset = index + len(marker)
            verify_frame(output, "login", mode == "boot")
            if mode in ("desktop", "gui"):
                for pattern in (guest.DESKTOP, guest.DOCK):
                    if not re.search(pattern, serial[offset:]):
                        raise AssertionError("no inner desktop or dock")
                verify_frame(output, "desktop")


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new directory on a Linux filesystem")
    parser.add_argument("--mode", choices=("version", "tcg", "boot", "desktop", "gui", "demo", "run"),
                        default="boot", help="demo builds an interactive image, run opens an existing demo")
    parser.add_argument("--cpus", type=int, choices=(1, 2, 4), default=2)
    parser.add_argument("--timeout", type=int, default=900)
    args = parser.parse_args()
    output = args.output.resolve()
    if args.mode == "run":
        try:
            report = json.loads((output / "result.json").read_text())
        except (OSError, ValueError) as error:
            parser.error(f"cannot read demo result.json: {error}")
        image = output / "outer.img"
        if (not isinstance(report, dict) or (report.get("status"), report.get("mode")) != ("BUILT", "demo")
                or not image.is_file() or image.is_symlink()):
            parser.error("--mode run requires a previously built demo directory")
        serial = output / ("session-" + uuid.uuid4().hex + ".log")
        command = build.desktop_qemu_command(image, serial, "NESTED", "5632")
        command[command.index("-smp") + 1] = str(args.cpus)
        subprocess.run(command, cwd=ROOT, check=True)
        return
    try:
        output.mkdir(parents=True, mode=0o700)
    except FileExistsError:
        parser.error(f"choose a new output directory, {output} already exists")
    token = uuid.uuid4().hex
    image = output / "outer.img"
    evidence = output / "inner"
    result = {"status": "FAIL", "token": token, "mode": args.mode, "outer_cpus": args.cpus}
    start = time.monotonic()
    try:
        result["runtime"] = stage_images(output, token, args.mode)
        if args.mode == "demo":
            result["status"] = "BUILT"
            return
        evidence.mkdir()

        def command(image, serial):
            return build.desktop_qemu_command(image, serial, "NESTED", "5632")

        def exercise(vm, disk, token, timeout):
            return observe(vm, disk, token, timeout, gui=args.mode == "gui")

        try:
            boot(image, output, token, args.cpus, args.timeout, exercise, command_factory=command)
        finally:
            collect(image, evidence)
        verify(evidence, token, args.mode)
        if args.mode == "gui":
            verify_window(output)
        result["status"] = "PASS"
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        result["seconds"] = round(time.monotonic() - start, 2)
        report = json.dumps(result, indent=2, ensure_ascii=False)
        (output / "result.json").write_text(report + "\n")
        print(report, flush=True)


if __name__ == "__main__":
    main()
