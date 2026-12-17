#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check native Pinyin in offline GTK 3 entries or an opt-in, signed-out QQ window."""
import argparse
from functools import partial
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import time
import uuid

from run_busyterm_qemu import seed_existing_image
import run_qq_qemu as qq
from run_wine_qemu import HOME, ROOT, GuestExt4, boot, build, require_unlocked, seed_desktop
from tools import linux_ime
from tools.elf_runtime import Elf


PROGRAM = "/apps/glibc-host/linux-ime-probe"
ICON = "/system/resources/icon/terminal.png"
ENGINE = {"id": "xingji.pinyin", "name": "星际拼音", "executable": "/apps/xingji-pinyin/inmeth_pinyin.elf",
          "abi_version": 1}
CHECKS = ("CHINESE_OK", "PASSWORD_FOCUS", "PASSWORD_OK", "EDITOR_FOCUS", "ENGLISH_OK", "SELECT_ALL_OK", "REPLACE_OK")


def compile_probe(binary):
    # Link by SONAME so hosts with only the unpacked SDK headers also work.
    libraries = ("libgtk-3.so.0", "libgdk-3.so.0", "libgobject-2.0.so.0", "libglib-2.0.so.0")
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", *linux_ime.gtk_cflags(),
                    ROOT / "tests/linux_ime_probe.c", "-Wl,--as-needed", *("-l:" + lib for lib in libraries),
                    "-o", binary], check=True)
    elf = Elf.read(binary)
    if (not elf or elf.interpreter != "/lib64/ld-linux-x86-64.so.2" or elf.rpath or elf.runpath
            or set(elf.needed) != {*libraries, "libc.so.6"}):
        raise ValueError("unexpected GTK probe linkage")
    for version in elf.requires.get("libc.so.6", ()):
        if not version.startswith("GLIBC_") or tuple(map(int, version[6:].split("."))) > (2, 34):
            raise ValueError("unexpected probe libc requirement " + version)


def stage_probe(stage, backend, marker):
    (stage / "system/config").mkdir(parents=True)
    (stage / "apps/glibc-host").mkdir(parents=True)
    home = seed_desktop(stage, "QQ.jlo" if backend == "qq-online" else "LinuxIME.jlo")
    settings = {"input_method": {"version": 1, "active": ENGINE["id"], "installed": [ENGINE], "mode": "en"}}
    (stage / "settings.json").write_text(json.dumps(settings, ensure_ascii=False), encoding="utf-8")
    if backend == "qq-online":
        return
    compile_probe(stage / PROGRAM[1:])
    (home / "LinuxIME.desktop").write_text(
        "[Desktop Entry]\nType=Application\nName=Linux IME\n"
        f"Path={HOME}\nTryExec={PROGRAM}\nExec={PROGRAM} {backend} {marker}\nIcon={ICON}\nTerminal=false\n")
    (home / "desktop/LinuxIME.jlo").write_text(json.dumps({"Path": HOME + "/LinuxIME.desktop", "Icon": ICON}))


def seed_copy(source, work, backend, marker, *, provision=stage_probe):
    image = qq.copy_fresh_image(source, work)
    with GuestExt4(image) as disk:
        if disk.read_file("/" + linux_ime.CACHE) != linux_ime.MODULE_CACHE:
            raise ValueError("base image does not contain the current GTK input module cache")
    stage = work / "stage"
    provision(stage, backend, marker)
    seed_existing_image(image, stage, work)
    (work / "seed-root.img").unlink()
    return image


def live_file(disk, path):
    # A read may fall between ext4 data and metadata updates.
    try:
        return disk.read_file(path)
    except (KeyError, OSError, ValueError, struct.error):
        return b""


def mode(disk):
    try:
        settings = json.loads(live_file(disk, "/settings.json"))["input_method"]
        if settings["active"] == ENGINE["id"]:
            return settings["mode"]
    except (KeyError, TypeError, ValueError):
        pass
    return None


def type_protected_fixture(vm):
    # StockVM.key writes every key to keyboard.log. Use only the fixed
    # synthetic fixture and discard even the in-memory monitor transcript.
    for key in "abc":
        start = len(vm.timeline)
        try:
            response = vm.monitor("sendkey " + key + " 40")
            if "unknown key" in response.lower():
                raise AssertionError
        except (AssertionError, OSError):
            raise AssertionError("could not send protected test input") from None
        finally:
            del vm.timeline[start:]
        time.sleep(.2)


def qq_words_visible(frame, count):
    # The pinned QQ build centers its account text at x=192. Compare each
    # 32x17 monochrome "你好" sample, excluding the blinking caret. This
    # catches both leaked spelling and dropped or duplicate GTK commits.
    if not qq.panel_visible(frame, "account"):
        return False
    width, _, pixels = frame
    if any(pixels[3 * (y * width + x)] < 140 for y in range(197, 214) for x in range(132, 192 - 16 * count)):
        return False
    for word in range(count):
        left = 192 - 16 * count + 32 * word
        mask = bytes(pixels[3 * (y * width + x)] < 140 for y in range(197, 214) for x in range(left, left + 32))
        if hashlib.sha256(mask).hexdigest()[:16] != "cf8524ba2ce47359":
            return False
    return True


def exercise_qq(vm, disk, marker, timeout, *, evidence):
    # Electron runs a different GLib context than the ordinary GTK probe.
    # Only type synthetic Pinyin into the empty account field. Never submit.
    qq.exercise(vm, disk, True, timeout, metrics={"first_panel_seconds": None})
    vm.click(110, 205)
    time.sleep(1.5)
    select_qq_words(vm, disk, evidence, save_frames=True)


def select_qq_words(vm, disk, evidence, *, save_frames):
    # Requires a focused empty account field on the disposable English-mode guest.
    vm.key("shift")
    vm.wait(lambda: mode(disk) == "zh", 15, "chinese-mode")
    raw = vm.runtime / "ime.tmp"
    for count, key in enumerate(("spc", "1"), 1):
        vm.text("nihao")
        time.sleep(.7)
        selected = time.monotonic()
        vm.key(key)
        deadline = selected + 3
        while time.monotonic() < deadline:
            qq.check_serial(vm.healthy())
            try:
                vm.monitor("screendump " + str(raw))
                frame = qq.read_ppm(raw)
            finally:
                raw.unlink(missing_ok=True)
            observed = time.monotonic()
            if observed < deadline and qq_words_visible(frame, count):
                if save_frames:
                    # Persist only the exact checked account frame, never a QR.
                    saved = vm.runtime / f"qq-ime-{count}.ppm"
                    saved.write_bytes(f"P6\n{frame[0]} {frame[1]}\n255\n".encode() + frame[2])
                    qq.ppm_to_png(saved, saved.with_suffix(".png"))
                evidence.append({"key": key, "words": count, "selection_ms": round((observed - selected) * 1000, 2)})
                break
            time.sleep(.02)
        else:
            raise AssertionError("QQ text did not appear within 3 seconds after selecting with " + key)


def exercise(vm, disk, marker, timeout, *, backend, evidence):
    deadline = time.monotonic() + timeout
    next_dialog = 0
    ready = "READY_" + backend.upper()

    def wait(label, expected_mode):
        nonlocal next_dialog
        while time.monotonic() < deadline:
            serial = vm.healthy()
            for error in ("WSOD HALTED", "WAYLAND_NATIVE_IME_CONTEXT_FAILED", "WAYLAND_NATIVE_INPUT_FAILED",
                          "WAYLAND_NATIVE_EVENT_OVERFLOW", "Cannot map ELF " + PROGRAM):
                if error in serial:
                    raise AssertionError(error)
            data = live_file(disk, marker)
            if b"FAIL_" in data:
                raise AssertionError("GTK probe rejected the input while waiting for " + label)
            if (label + "\n").encode() in data and mode(disk) == expected_mode:
                evidence.append({"stage": label, "mode": expected_mode})
                print(label, expected_mode, flush=True)
                return
            if label == ready and not data and time.monotonic() >= next_dialog:
                vm.approve_permission()
                next_dialog = time.monotonic() + 2
            time.sleep(.15)
        raise AssertionError(f"timeout waiting for {label} in mode {expected_mode}")

    wait(ready, "en")
    vm.key("shift")
    wait(ready, "zh")
    vm.text("nihao ")
    wait("CHINESE_OK", "zh")
    wait("PASSWORD_FOCUS", "zh")
    vm.screenshot("chinese")
    type_protected_fixture(vm)
    wait("PASSWORD_OK", "zh")
    wait("EDITOR_FOCUS", "zh")
    vm.key("shift")
    wait("EDITOR_FOCUS", "en")
    vm.text("xyz")
    wait("ENGLISH_OK", "en")
    vm.key("ctrl-a")
    wait("SELECT_ALL_OK", "en")
    vm.key("q")
    wait("REPLACE_OK", "en")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / os.environ.get("QQ_IMAGE", "out/qq/XJ380-qq.img"))
    parser.add_argument("--output", type=Path, required=True, help="new directory for evidence")
    parser.add_argument("--backend", choices=("x11", "wayland", "qq-online"), required=True,
                        help="GTK probes are offline. qq-online contacts QQ without submitting a login.")
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("--timeout must be positive")
    require_unlocked(ROOT)
    output = args.output.resolve()
    output.mkdir(parents=True)
    online = args.backend == "qq-online"
    os.environ["QQ_NETWORK"] = "user" if online else "none"
    marker = HOME + "/linux-ime-" + uuid.uuid4().hex
    result = {"status": "FAIL", "backend": args.backend, "stages": []}
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-linux-ime-") as folder:
            image = seed_copy(args.image, Path(folder), args.backend, marker)
            if online:
                boot(image, output, marker, 4, args.timeout, command_factory=build.qq_qemu_command,
                     desktop_test=partial(exercise_qq, evidence=result["stages"]), icon_point=(1175, 305),
                     keep_screenshots={"qq-ime-1", "qq-ime-2"})
            else:
                boot(image, output, marker, 4, args.timeout, command_factory=build.qq_qemu_command,
                     desktop_test=partial(exercise, backend=args.backend, evidence=result["stages"]),
                     keep_screenshots={"desktop", "chinese", "complete"})
                with GuestExt4(image) as disk:
                    expected = ("READY_" + args.backend.upper(), *CHECKS)
                    if disk.read_file(marker) != "".join(name + "\n" for name in expected).encode():
                        raise AssertionError("unexpected GTK progress record after shutdown")
        result["status"] = "PASS"
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("PASS", args.backend, output / "result.json")


if __name__ == "__main__":
    main()
