#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check X11 click/key/wheel latency under ext4 load in an offline disposable QQ image."""
import argparse
from functools import partial
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time

import run_linux_ime_qemu as ime
from run_qq_perf_qemu import INTERACTION_LIMIT_SECONDS, capture, counter_delta, counters, sent
from run_wine_qemu import HOME, ROOT, GuestExt4, boot, build, require_unlocked, seed_desktop


PROGRAM = "/apps/glibc-host/interaction-probe"
COLORS = {"ready": "117965", "active": "145d8b", "first": "2057e0", "second": "2b97b3",
          "key": "cf4054", "wheel": "8042cc"}


def provision(stage, backend, args):
    (stage / "system/config").mkdir(parents=True)
    (stage / "apps/glibc-host").mkdir(parents=True)
    home = seed_desktop(stage, "Interaction.jlo")
    if args.reads or args.lookups:
        with (home / ".interaction-pages").open("xb") as pages:
            for i in range(128):
                pages.write(struct.pack("<I4088xI", i, i ^ 0xffffffff))
    settings = {"input_method": {"version": 1, "active": ime.ENGINE["id"], "installed": [ime.ENGINE], "mode": "en"}}
    (stage / "settings.json").write_text(json.dumps(settings))
    binary = stage / PROGRAM[1:]
    libraries = ("libgtk-3.so.0", "libgdk-3.so.0", "libgobject-2.0.so.0", "libglib-2.0.so.0", "libcairo.so.2")
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", *ime.linux_ime.gtk_cflags(),
                    ROOT / "tests/linux_interaction_probe.c", "-Wl,--as-needed", *("-l:" + lib for lib in libraries),
                    "-o", binary], check=True)
    elf = ime.Elf.read(binary)
    if (not elf or elf.interpreter != "/lib64/ld-linux-x86-64.so.2" or elf.rpath or elf.runpath
            or set(elf.needed) != {*libraries, "libc.so.6"}):
        raise ValueError("unexpected GTK probe linkage")
    (home / "Interaction.desktop").write_text(
        "[Desktop Entry]\nType=Application\nName=Interaction\n"
        f"Path={HOME}\nTryExec={PROGRAM}\nExec={PROGRAM} {backend} {args.writers} {args.burst} "
        f"{args.reads} {args.lookups}\n"
        f"Icon={ime.ICON}\nTerminal=false\n")
    (home / "desktop/Interaction.jlo").write_text(json.dumps({"Path": HOME + "/Interaction.desktop", "Icon": ime.ICON}))


def visible(frame, name):
    width, height, pixels = frame
    if (width, height) != (1280, 768) or len(pixels) != width * height * 3:
        return False
    color = bytes.fromhex(COLORS[name])
    # Probe the conversation pane, clear of the pointer and sidebar. Sampling
    # distant points rules out a partial redraw or a coincidentally matching icon.
    for x, y in ((525, 185), (870, 185), (690, 360), (525, 550), (870, 550)):
        offset = (y * width + x) * 3
        if any(abs(a - b) > 2 for a, b in zip(pixels[offset:offset + 3], color)):
            return False
    return True


def wait_ready(vm, timeout, target):
    deadline = time.monotonic() + timeout
    next_check = 0
    while time.monotonic() < deadline:
        ime.qq.check_serial(vm.healthy())
        if visible(capture(vm), target):
            return
        if target == "ready" and time.monotonic() >= next_check:
            vm.approve_permission()
            next_check = time.monotonic() + 2
        time.sleep(.15)
    raise AssertionError("timeout waiting for the X11 interaction probe to be " + target)


def move(vm, x, y):
    # The ordinary desktop click has already calibrated the USB pointer.
    dx, dy = x - vm.pointer[0], y - vm.pointer[1]
    while dx or dy:
        sx, sy = max(-28, min(28, dx)), max(-28, min(28, dy))
        vm.monitor(f"mouse_move {sx} {sy}")
        dx, dy = dx - sx, dy - sy
        time.sleep(.025)
    vm.pointer = x, y
    time.sleep(.08)


def latency(vm, command, expected):
    if visible(capture(vm), expected):
        raise AssertionError("unexpected pre-existing " + expected + " frame")
    vm.monitor(command)
    start = sent(vm, command)
    if command == "mouse_button 1":
        time.sleep(.035)
        vm.monitor("mouse_button 0")
    # Keep measuring late frames so the report shows how far they missed the limit.
    deadline = start + 60
    while time.monotonic() < deadline:
        frame = capture(vm)
        now = time.monotonic()
        if now >= deadline:
            break
        if visible(frame, expected):
            ime.qq.check_serial(vm.healthy())
            return now - start
        time.sleep(.01)
    ime.qq.check_serial(vm.healthy())
    raise AssertionError("no " + expected + " frame within 60 seconds")


def exercise(vm, disk, marker, timeout, *, result):
    wait_ready(vm, timeout, "ready")
    vm.click(500, 190)  # start writers without selecting either conversation
    wait_ready(vm, 30, "active")
    samples = result["samples_seconds"]
    stats = result["blockstats"] = {action: [] for action in samples}
    for index in range(result["rounds"]):
        move(vm, 220, 365 if index % 2 else 190)
        for action, command, expected in (("click", "mouse_button 1", "second" if index % 2 else "first"),
                                          ("key", "sendkey w 35", "key"),
                                          ("wheel", "mouse_move 0 0 1", "wheel")):
            # Take the snapshots outside the measured input-to-frame window.
            # The VM-wide deltas distinguish slow storage from a writer that
            # lost the race for the mount while other writers kept advancing.
            before = counters(vm)
            elapsed = latency(vm, command, expected)
            stats[action].append(counter_delta(before, counters(vm)))
            samples[action].append(elapsed)
            result["worst_seconds"][action] = max(samples[action])
            print(f"round {index + 1} {action}: {elapsed:.4f} s", flush=True)
            time.sleep(.1)


def verify_progress(result, record):
    sequence, view, *counts = struct.unpack("<64I", record)
    result["worker_writes"] = counts[:result["writers"]]
    result["checked_paths"] = counts[-3]
    if counts[-3] != result["rounds"] * result.get("lookups", 0):
        raise AssertionError("foreground path lookups did not complete")
    result["checked_pages"] = counts[-2]
    if counts[-2] != result["rounds"] * result.get("reads", 0):
        raise AssertionError("foreground page reads did not complete")
    if (sequence < 2 + 3 * result["rounds"] or view != 4 or counts[-1] != result["burst"]
            or any(n < 2 for n in result["worker_writes"])):
        raise AssertionError("foreground or worker writes did not complete")
    if max(result["worst_seconds"].values()) >= INTERACTION_LIMIT_SECONDS:
        raise AssertionError(f"every interaction must take strictly less than {INTERACTION_LIMIT_SECONDS} seconds")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True, help="fresh image with no user registry")
    parser.add_argument("--output", type=Path, required=True, help="new results directory")
    parser.add_argument("--writers", type=int, default=2, help="0 to 16 background file writers")
    parser.add_argument("--burst", type=int, default=1, help="1 to 256 foreground writes before each redraw")
    parser.add_argument("--reads", type=int, default=0, help="0 to 4096 checked 4 KiB reads per pane selection")
    parser.add_argument("--lookups", type=int, default=0, help="0 to 512 open/close pairs per pane selection")
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--timeout", type=int, default=150, help="startup timeout in seconds")
    args = parser.parse_args()
    if not 0 <= args.writers <= 16 or not 0 <= args.reads <= 4096 or not 1 <= args.burst <= 256 \
            or not 0 <= args.lookups <= 512 or min(args.rounds, args.timeout) < 1 \
            or not args.image.is_file():
        parser.error("expected an image, 0–16 writers, 0–4096 reads, 0–512 lookups, 1–256 writes and positive times")
    require_unlocked(ROOT)
    args.output.mkdir(parents=True)
    os.environ["QQ_NETWORK"] = "none"
    result = {"status": "FAIL", "writers": args.writers, "burst": args.burst, "reads": args.reads,
              "lookups": args.lookups, "rounds": args.rounds,
              "exclusive_limit_seconds": INTERACTION_LIMIT_SECONDS,
              "samples_seconds": {"click": [], "key": [], "wheel": []}, "worst_seconds": {}}
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-interaction-") as work:
            image = ime.seed_copy(args.image, Path(work), "x11", args, provision=provision)
            boot(image, args.output, None, 4, args.timeout, desktop_test=partial(exercise, result=result),
                 command_factory=build.qq_qemu_command, keep_screenshots={"failure"})
            with GuestExt4(image) as disk:
                verify_progress(result, disk.read_file(HOME + "/.interaction-ui"))
            ime.qq.check_serial((args.output / "serial.log").read_text(errors="replace"))
            result["status"] = "PASS"
    except (Exception, SystemExit) as error:
        result["error"] = str(error) or type(error).__name__
        raise
    finally:
        (args.output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        print(result["status"], result["worst_seconds"], flush=True)


if __name__ == "__main__":
    main()
