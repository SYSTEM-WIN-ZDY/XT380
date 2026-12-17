#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run a private raw XJ380 image on a single VirGL display.

Set GTAVC_IMAGE to the absolute path of the prepared image outside Git.
Example for a fresh, disposable WSL session (leave off --offscreen to play):

    python3 tools/run_gtavc.py start --work /tmp/vc1 --offscreen --adapter NVIDIA --audio wav --auto
    python3 tools/run_gtavc.py control --work /tmp/vc1 screenshot menu
    python3 tools/run_gtavc.py control --work /tmp/vc1 key ret
    python3 tools/run_gtavc.py control --work /tmp/vc1 move 50 -10
    python3 tools/run_gtavc.py control --work /tmp/vc1 click 400 650

The VM stays running after startup. Check any file permission dialog before
clicking. Use normal guest shutdown. 'quit' stops QEMU without a guest shutdown.
The default snapshot discards all writes on exit. Use --persist on an owned
test disk to keep saves, then pass --credentials from the first run on reboots.
"""
from __future__ import annotations

import argparse
import ctypes as c
import json
import os
from pathlib import Path
import re
import secrets
import socket
import struct
import subprocess
import sys
import time

if __package__:
    from .build_guard import require_unlocked
    from .gtavc_image import external_path
else:
    from build_guard import require_unlocked
    from gtavc_image import external_path


ROOT = Path(__file__).resolve().parents[1]
ENTRY = "/apps/gtavc.desktop"


def host_gl() -> str:
    """Identify SDL's actual renderer with a hidden context, before booting."""
    sdl = c.CDLL("libSDL2-2.0.so.0")
    sdl.SDL_GetError.restype = c.c_char_p
    sdl.SDL_CreateWindow.restype = c.c_void_p
    sdl.SDL_GL_CreateContext.argtypes = [c.c_void_p]
    sdl.SDL_GL_CreateContext.restype = c.c_void_p
    sdl.SDL_GL_GetProcAddress.restype = c.c_void_p
    if sdl.SDL_Init(0x20):  # SDL_INIT_VIDEO
        raise RuntimeError(sdl.SDL_GetError())
    try:
        # SDL_GL_CONTEXT_MAJOR_VERSION, MINOR_VERSION, PROFILE_MASK (core).
        for attribute, value in ((17, 3), (18, 2), (21, 1)):
            if sdl.SDL_GL_SetAttribute(attribute, value):
                raise RuntimeError(sdl.SDL_GetError())
        window = sdl.SDL_CreateWindow(b"XJ380 GL check", 0, 0, 64, 64, 2 | 8)  # OPENGL | HIDDEN
        if not window or not sdl.SDL_GL_CreateContext(window):
            raise RuntimeError(sdl.SDL_GetError())
        address = sdl.SDL_GL_GetProcAddress(b"glGetString")
        if not address:
            raise RuntimeError("SDL did not expose glGetString")
        return c.CFUNCTYPE(c.c_char_p, c.c_uint)(address)(0x1F01).decode()
    finally:
        sdl.SDL_Quit()


def gl_environment(args):
    env = os.environ.copy()
    env["SDL_VIDEODRIVER"] = "offscreen" if args.offscreen else "x11"
    if args.software:
        env.update(LIBGL_ALWAYS_SOFTWARE="1", GALLIUM_DRIVER="llvmpipe")
        env.pop("MESA_D3D12_DEFAULT_ADAPTER_NAME", None)
    elif args.adapter or Path("/dev/dxg").exists():
        # SDL offscreen on WSL otherwise often selects llvmpipe silently.
        env.pop("LIBGL_ALWAYS_SOFTWARE", None)
        env["GALLIUM_DRIVER"] = "d3d12"
        if args.adapter:
            env["MESA_D3D12_DEFAULT_ADAPTER_NAME"] = args.adapter
    return env


def checked_renderer(args, env):
    probe = subprocess.run([sys.executable, str(Path(__file__).resolve()), "_gl"], env=env,
                           capture_output=True, text=True, timeout=20)
    if probe.returncode or not probe.stdout.strip():
        raise RuntimeError("host SDL OpenGL check failed: " + probe.stderr)
    renderer = probe.stdout.strip()
    software = any(word in renderer.lower() for word in ("llvmpipe", "softpipe", "swrast", "software", "swiftshader"))
    if args.software != software or (args.adapter and args.adapter.lower() not in renderer.lower()):
        raise RuntimeError(f"unexpected host GL renderer: {renderer}. Use --software for a software control.")
    return renderer


def command(args, image: Path, work: Path):
    def escaped(path):
        return str(path).replace(",", ",,")

    cpu = ["-accel", "tcg", "-cpu", "max"] if args.tcg else ["-accel", "kvm", "-cpu", "host"]
    audio = args.audio + ",id=sound"
    if args.audio == "wav":
        audio += f",path={escaped(work / 'hda.wav')},out.frequency=48000,out.channels=2,out.format=s16"
    return ["qemu-system-x86_64", "-name", "XJ380-GTAVC", "-machine", "q35", *cpu, "-smp", "4",
            "-m", str(args.memory), "-bios", str(ROOT / "OVMF.fd"), "-nic", "none", "-no-reboot",
            "-display", "sdl,gl=on", "-vga", "none", "-device", "virtio-vga-gl",
            "-device", "ich9-intel-hda", "-device", "hda-output,audiodev=sound", "-audiodev", audio,
            "-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0",
            "-drive", f"if=none,id=system,format=raw,file={escaped(image)}" + ("" if args.persist else ",snapshot=on"),
            "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0",
            "-serial", "file:serial.log", "-parallel", "none", "-monitor", "none", "-qmp", "unix:qmp.sock,server=on,wait=off"]


class QMP:
    """One local connection per action. Ignore asynchronous events before a reply."""

    def __init__(self, work):
        self.work = work
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(15)

    def __enter__(self):
        try:
            self.sock.connect(str(self.work / "qmp.sock"))
            self.stream = self.sock.makefile("rb")
            if "QMP" not in self.receive():
                raise RuntimeError("expected QMP greeting")
            self.call("qmp_capabilities")
            return self
        except BaseException:
            self.__exit__()
            raise

    def __exit__(self, *_):
        if hasattr(self, "stream"):
            self.stream.close()
        self.sock.close()

    def receive(self):
        line = self.stream.readline()
        if not line:
            raise RuntimeError("QMP disconnected")
        return json.loads(line)

    def call(self, name, **arguments):
        self.sock.sendall(json.dumps({"execute": name, "arguments": arguments}).encode() + b"\r\n")
        while True:
            response = self.receive()
            if "error" in response:
                raise RuntimeError(response["error"]["desc"])
            if "return" in response:
                return response["return"]

    def key(self, chord, duration=45):
        keys = [{"type": "qcode", "data": key} for key in chord.split("-")]
        self.call("send-key", keys=keys, **{"hold-time": duration})
        time.sleep(duration / 1000 + .14)

    def text(self, value):
        keys = {"/": "slash", ".": "dot", " ": "spc", "-": "minus", "_": "shift-minus"}
        for ch in value:
            self.key(keys.get(ch, ch))

    def move(self, dx, dy):
        # Keep the PS/2 reports small enough for ordinary relative mouse input.
        while dx or dy:
            x, y = max(-64, min(64, dx)), max(-64, min(64, dy))
            self.call("input-send-event", events=[{"type": "rel", "data": {"axis": axis, "value": value}}
                                                  for axis, value in (("x", x), ("y", y)) if value])
            dx -= x
            dy -= y
            time.sleep(.025)

    def click(self, x=None, y=None):
        if x is not None:
            if not (0 <= x <= 4096 and 0 <= y <= 4096):
                raise ValueError("invalid mouse position")
            self.move(-2560, -2560)
            time.sleep(.25)
            self.move(x, y)
            time.sleep(.25)
        for down in (True, False):
            self.call("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])
            time.sleep(.1)

    def screenshot(self, label):
        if not re.fullmatch("[a-zA-Z0-9_-]+", label):
            raise ValueError("use a screenshot name without extension or directory")
        path = self.work / (label + ".png")
        if os.path.lexists(path):
            raise ValueError(f"refusing to overwrite {path}")
        # QMP's CPU display surface can disappear as soon as VirGL takes over.
        helpers = str(ROOT / "tests")
        if helpers not in sys.path:
            sys.path.insert(0, helpers)
        from run_browser_qemu import ppm_to_png

        raw = self.work / "capture.ppm"
        if os.path.lexists(raw):
            raise RuntimeError("stale capture in " + str(self.work))
        if (self.work / "capture.so").is_file():
            # A stationary desktop may need a host SDL expose event. The guest
            # receives no synthetic keyboard or pointer input for a screenshot.
            request = self.work / "capture.request"
            request.touch(exist_ok=False)
            try:
                deadline = time.monotonic() + 10
                while not raw.exists():
                    if time.monotonic() > deadline:
                        raise TimeoutError("no GL frame available, check " + str(self.work / "qemu.log"))
                    time.sleep(.05)
            finally:
                request.unlink(missing_ok=True)
        else:
            from x11_window_capture import capture_pid

            # Only capture the QEMU process at the other end of this QMP socket.
            pid, _, _ = struct.unpack("3i", self.sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            shot = capture_pid(pid)
            if not shot:
                raise RuntimeError(f"no visible X11 window belonging to QEMU {pid}")
            width, height, pixels, _ = shot
            with raw.open("xb") as output:
                output.write(f"P6\n{width} {height}\n255\n".encode())
                output.write(pixels)
        try:
            ppm_to_png(raw, path)
        finally:
            raw.unlink(missing_ok=True)
        print(path, flush=True)


def await_serial(work, pattern, start=0, timeout=150):
    deadline = time.monotonic() + timeout
    with (work / "serial.log").open("rb") as stream:
        stream.seek(start)
        tail = b""
        while time.monotonic() < deadline:
            tail += stream.read()
            if re.search(pattern, tail):
                return
            if not (work / "qmp.sock").exists():
                raise RuntimeError(f"QEMU exited, see {work / 'qemu.log'}")
            tail = tail[-2048:]
            time.sleep(.2)
    raise TimeoutError(f"missing serial marker {pattern!r}, inspect {work / 'serial.log'}")


def launch(work, toggle_ime):
    start = (work / "serial.log").stat().st_size
    with QMP(work) as qmp:
        qmp.key("meta_l-r")
    await_serial(work, b"Process Name: elfrun", start, 40)
    time.sleep(2)
    with QMP(work) as qmp:
        if toggle_ime:
            qmp.key("shift")  # Fresh accounts start with Chinese Pinyin active.
            time.sleep(1)
        qmp.key("ctrl-a")
        qmp.key("backspace")
        qmp.text(ENTRY)
        qmp.key("ret")
    time.sleep(3)
    with QMP(work) as qmp:
        qmp.screenshot(f"launch-{time.time_ns()}")
    print("Shortcut submitted. Inspect the screenshot for any file-access prompt.", flush=True)


def automate(args, work):
    if args.credentials:
        account = json.loads(args.credentials.read_text())
    else:
        account = {"username": "vcplayer", "password": secrets.token_hex(8)}
        with (work / "credentials.json").open("x") as output:
            os.fchmod(output.fileno(), 0o600)
            json.dump(account, output)
    if not re.fullmatch("[a-z0-9]{1,63}", account["password"]):
        raise ValueError("expected a disposable test account password containing lowercase letters and digits")
    await_serial(work, b"XJ380 Boot Manager|Process Name: login")
    if b"Root Dir Open Success." not in (work / "serial.log").read_bytes():
        with QMP(work) as qmp:
            qmp.key("ret")
    await_serial(work, b"Process Name: login")
    time.sleep(4)
    with QMP(work) as qmp:
        qmp.screenshot("login")
        if not args.credentials:
            qmp.text(account["username"])
            qmp.key("tab")
            qmp.text(account["password"])
            qmp.key("tab")
        qmp.text(account["password"])
        qmp.key("ret")
    await_serial(work, rb"graphics: dock launch attempt=\d+ pid=\d+")
    time.sleep(3)
    with QMP(work) as qmp:
        qmp.screenshot("desktop")
    launch(work, not args.credentials)


def start(args, work):
    require_unlocked(ROOT)
    image = external_path("GTAVC_IMAGE", Path(os.environ.get("GTAVC_IMAGE", "")))
    if not image.is_file() or image.suffix.lower() != ".img" or image.stat().st_nlink != 1:
        raise ValueError("GTAVC_IMAGE must be a regular private .img file without hard links")
    if not args.tcg and not os.access("/dev/kvm", os.R_OK | os.W_OK):
        raise RuntimeError("/dev/kvm is unavailable. Use --tcg for an explicit slow CPU control.")
    env = gl_environment(args)
    renderer = checked_renderer(args, env)
    work.mkdir(mode=0o700)
    cmd = command(args, image, work)
    env["TMPDIR"] = str(work)
    if args.offscreen:
        source = ROOT / "integration/gtavc/host_capture.c"
        subprocess.run(["cc", "-std=c11", "-O2", "-fPIC", "-shared", "-Wl,--no-undefined", str(source),
                        "-o", str(work / "capture.so"), "-l:libSDL2-2.0.so.0", "-ldl"], check=True)
        # A relative name also supports spaces in the private working directory.
        env["LD_PRELOAD"] = "./capture.so"
    with (work / "qemu.log").open("xb") as log:
        process = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
                                   start_new_session=True, cwd=work, env=env)
    session = {"command": cmd, "pid": process.pid, "host_renderer": renderer, "sdl": env["SDL_VIDEODRIVER"]}
    (work / "session.json").write_text(json.dumps(session, indent=2) + "\n")
    print(f"QEMU pid={process.pid} host={renderer} logs={work}", flush=True)
    deadline = time.monotonic() + 30
    while not (work / "qmp.sock").exists():
        if process.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f"QEMU startup failed, see {work / 'qemu.log'}")
        time.sleep(.1)
    with QMP(work) as qmp:
        print(qmp.call("query-status"), qmp.call("query-kvm"), flush=True)
    if args.auto:
        automate(args, work)


def control(args, work):
    if args.action == "run":
        return launch(work, False)
    with QMP(work) as qmp:
        if args.action == "status":
            print(qmp.call("query-status"))
        elif args.action == "key":
            qmp.key(args.chord, args.ms)
        elif args.action == "text":
            qmp.text(args.value)
        elif args.action == "click":
            if len(args.position) not in (0, 2):
                raise ValueError("click takes either no coordinates or both x and y")
            qmp.click(*args.position)
        elif args.action == "move":
            qmp.move(args.dx, args.dy)
        elif args.action == "screenshot":
            qmp.screenshot(args.label)
        elif args.action == "powerdown":
            qmp.call("system_powerdown")
        elif args.action == "quit":
            qmp.call("quit")


def parser():
    cli = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = cli.add_subparsers(dest="mode", required=True)
    vm = sub.add_parser("start", help="start QEMU and leave it running")
    vm.add_argument("--work", required=True, type=Path, help="new private directory outside all Git checkouts")
    vm.add_argument("--memory", type=int, default=4096, help="guest RAM in MiB")
    vm.add_argument("--offscreen", action="store_true", help="use SDL offscreen instead of a visible X11 window")
    vm.add_argument("--persist", action="store_true", help="write the specified test disk instead of a temporary snapshot")
    vm.add_argument("--tcg", action="store_true", help="slow CPU emulation without KVM")
    choice = vm.add_mutually_exclusive_group()
    choice.add_argument("--adapter", help="WSL D3D12 adapter substring to require, e.g. NVIDIA")
    choice.add_argument("--software", action="store_true", help="explicit VirGL software-host control via llvmpipe")
    vm.add_argument("--audio", choices=("pa", "wav", "none"), default="pa")
    vm.add_argument("--auto", action="store_true", help="use normal first-account setup, then send Win+R and the shortcut")
    vm.add_argument("--credentials", type=Path, help="for --auto on an existing test disk, reuse its credentials.json")
    ctl = sub.add_parser("control", help="interact only with this test VM over QMP")
    ctl.add_argument("--work", required=True, type=Path)
    actions = ctl.add_subparsers(dest="action", required=True)
    for action in ("run", "status", "powerdown", "quit"):
        actions.add_parser(action)
    key = actions.add_parser("key")
    key.add_argument("chord", help="QEMU key or chord, e.g. ret or ctrl-a")
    key.add_argument("--ms", type=int, default=45)
    actions.add_parser("text").add_argument("value")
    actions.add_parser("click").add_argument("position", type=int, nargs="*")
    move = actions.add_parser("move")
    move.add_argument("dx", type=int)
    move.add_argument("dy", type=int)
    actions.add_parser("screenshot").add_argument("label")
    return cli


def main():
    if sys.argv[1:] == ["_gl"]:
        print(host_gl())
        return
    args = parser().parse_args()
    work = external_path("--work", args.work)
    if len(os.fsencode(work / "qmp.sock")) > 107:
        raise ValueError("choose a shorter --work path for the QMP socket")
    if args.mode == "start":
        start(args, work)
    else:
        control(args, work)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(str(error))
