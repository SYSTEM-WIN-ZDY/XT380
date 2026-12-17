#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Boot a disposable copy, launch Firefox from the native desktop and check real Canvas pixels."""
from __future__ import annotations

import argparse
from collections import Counter
from contextlib import contextmanager, nullcontext
import http.server
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import threading
import time

from run_browser_qemu import read_ppm
from run_busyterm_qemu import ROOT, TerminalVM, seed_existing_image
from tools import firefox_runtime, ninja_build
from tools.build_guard import require_unlocked


HTTP_ADDRESS = "10.0.2.100"


@contextmanager
def local_http(output: Path):
    """Expose only our fixture via a private QEMU guest-forward rule."""
    served = threading.Event()

    class Page(http.server.BaseHTTPRequestHandler):
        # Send headers and payload together and finish this one-page exchange.
        wbufsize = 16384

        def do_GET(self):
            if self.path != "/index.html":
                self.send_response(204)
                self.end_headers()
                return
            page = (firefox_runtime.RESOURCES / "index.html").read_text()
            data = page.replace("这个页面从本机磁盘加载，无需联网。", "这个页面来自隔离的 HTTP 测试服务。").encode()
            agent = self.headers.get("User-Agent", "")
            (output / "request.log").write_text(self.path + "\n" + agent + "\n")
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(data)
            if "Firefox/" in agent:
                served.set()

    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Page) as server:
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            yield server.server_port
            if not served.is_set():
                raise AssertionError("the HTTP fixture received no Firefox request")
        finally:
            server.shutdown()
            worker.join()


def seed_copy(image: Path, folder: Path, http_test: bool) -> Path:
    disk = folder / "test.img"
    shutil.copyfile(image, disk)
    stage = folder / "seed"
    home = stage / "users/runtimeprobe"
    home.mkdir(parents=True)
    # The default test relies on first-login seeding. HTTP mode adds a separate
    # user shortcut so the installed desktop entry and application stay intact.
    shortcut = "Firefox.jlo"
    if http_test:
        shortcut = "FirefoxHTTP.jlo"
        descriptor = (firefox_runtime.RESOURCES / "Firefox.desktop").read_text()
        (home / "FirefoxHTTP.desktop").write_text(descriptor.replace(
            "file:///apps/firefox-tests/index.html", f"http://{HTTP_ADDRESS}/index.html"))
        entry = json.loads((firefox_runtime.RESOURCES / "Firefox.jlo").read_text())
        entry["Path"] = "/users/runtimeprobe/FirefoxHTTP.desktop"
        (home / "desktop").mkdir()
        (home / "desktop" / shortcut).write_text(json.dumps(entry))
    (home / "desktop_icons.dat").write_bytes(struct.pack("<III256si", 0x49434f4e, 1, 1, shortcut.encode(), 62))
    (stage / "apps/glibc-host").mkdir(parents=True)
    (stage / "system/config").mkdir(parents=True)
    (stage / "settings.json").write_text(json.dumps({"input_method": {"mode": "en"}}))

    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name, kind, *([True] * 7), 0, 0, 0, password)

    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account(b"Root", 0, b"") + account(b"runtimeprobe", 2, b"fox123") + bytes(168 * 126))
    seed_existing_image(disk, stage, folder)
    return disk


def canvas_visible(frame) -> bool:
    width, height, pixels = frame
    if (width, height) != (1280, 768):
        return False
    # Use the exposed part of the canvas. First-run Firefox dims the page
    # during the consent animation. Never click through that dialog.
    def pixel(x, y):
        start = (y * width + x) * 3
        return pixels[start:start + 3]

    sampled = Counter(pixel(x, y) for y in range(155, 588, 2) for x in range(928, 1240, 2))
    colors = [rgb for rgb, count in sampled.most_common(10) if count > 150]
    palettes = (((48, 91, 228), (18, 175, 136), (255, 218, 119)),
                ((24, 46, 114), (9, 87, 68), (127, 109, 60)),
                ((24, 34, 71), (16, 55, 48), (75, 66, 44)))

    def present(expected):
        return any(all(abs(a - b) <= 4 for a, b in zip(rgb, expected)) for rgb in colors)

    if not any(all(map(present, palette)) for palette in palettes):
        return False
    # Without broker-readable fonts the XJ380 masthead becomes five wide
    # hexadecimal placeholder boxes. Compare the ink span against the real label.
    ink = [x for x in range(150, 302) if any(pixel(x, y)[1] + 15 < pixel(140, y)[1] for y in range(195, 242))]
    return bool(ink) and 50 <= ink[-1] - ink[0] <= 80


def boot(disk: Path, output: Path, runtime: Path, timeout: int, port: int | None) -> None:
    vm = TerminalVM(output, runtime)
    command = ninja_build.desktop_qemu_command(disk, output / "serial.log", "FIREFOX", "7168")
    if port:
        command[command.index("-nic") + 1] = (
            f"user,model=e1000,restrict=on,guestfwd=tcp:{HTTP_ADDRESS}:80-tcp:127.0.0.1:{port}")
    command[command.index("-display") + 1] = "none"
    command[command.index("-monitor") + 1] = f"unix:{runtime}/hmp.sock,server=on,wait=off"
    command.extend(["-qmp", f"unix:{runtime}/qmp.sock,server=on,wait=off"])
    # StockVM reads serial.log from the short socket directory.
    (runtime / "serial.log").symlink_to(output / "serial.log")
    with (output / "qemu.log").open("wb") as log:
        vm.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            if "Root Dir Open Success." not in vm.serial():
                vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")

            def visible(name, condition, seconds=90):
                deadline = time.monotonic() + seconds
                while time.monotonic() < deadline:
                    vm.healthy()
                    if condition(read_ppm(vm.screenshot(name))):
                        return
                    time.sleep(2)
                raise AssertionError(f"timed out waiting for {name}")

            def pixel(frame, x, y):
                width, height, pixels = frame
                if (width, height) != (1280, 768):
                    return (0, 0, 0)
                return pixels[(y * width + x) * 3:(y * width + x + 1) * 3]

            visible("login", lambda frame: all(min(pixel(frame, x, 182)) > 220 for x in (155, 380)))
            time.sleep(1)
            vm.click(210, 180)
            vm.text("fox123")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            visible("desktop", lambda frame: pixel(frame, 1160, 280)[0] > 200 and pixel(frame, 1175, 305)[0] > 190)
            vm.click(1175, 287, double=True)
            for _ in range(30):
                vm.healthy()
                if "execve process name :firefox " in vm.serial():
                    break
                vm.approve_permission()
                time.sleep(1)
            vm.wait(lambda: "execve process name :firefox-bin " in vm.serial(), 60, "firefox-bin")
            vm.wait(lambda: "WAYLAND_NATIVE_WINDOW" in vm.serial(), timeout, "native-window")
            visible("firefox", canvas_visible, timeout)
            time.sleep(5)
            if not canvas_visible(read_ppm(vm.screenshot("firefox-stable"))):
                raise AssertionError("Firefox did not retain the JavaScript-rendered page")
            vm.healthy()
            print("PASS: Firefox desktop shortcut, native window, font rendering and JavaScript Canvas")
        finally:
            if vm.process.poll() is None:
                try:
                    vm.monitor("quit")
                    vm.process.wait(timeout=10)
                except (OSError, subprocess.TimeoutExpired):
                    vm.process.kill()
                    vm.process.wait()


def main() -> None:
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / os.environ.get("FIREFOX_IMAGE", "out/firefox/XJ380-firefox.img"))
    parser.add_argument("--output", type=Path, required=True, help="new directory for screenshots and logs")
    parser.add_argument("--timeout", type=int, default=420)
    parser.add_argument("--http", action="store_true", help="serve the page through isolated e1000 and QEMU guestfwd")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    with tempfile.TemporaryDirectory(prefix="xj380-ff-") as temporary:
        runtime = Path(temporary)
        disk = seed_copy(args.image, runtime, args.http)
        with local_http(output) if args.http else nullcontext() as port:
            boot(disk, output, runtime, args.timeout, port)


if __name__ == "__main__":
    main()
