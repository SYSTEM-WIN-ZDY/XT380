"""Run the installed demo through ordinary login, desktop and file consent.

Only a disposable image clone receives test accounts and current production
artifacts. No kernel fault wrapper or replacement login is used.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import time
import wave
from unittest import mock

from run_browser_launch_qemu import StockVM
from run_browser_qemu import read_ppm

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.ninja_build import qemu_cmd


def run(command):
    subprocess.run([str(value) for value in command], check=True, cwd=ROOT)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--full-track", action="store_true")
    parser.add_argument("--relaunch", action="store_true", help="After the full track, launch a one-second WAV demo")
    parser.add_argument("--codec", help="Override the project's HDA_CODEC setting")
    parser.add_argument("--backend", help="Override the project's AUDIO_BACKEND setting")
    parser.add_argument("--trace", action="store_true", help="Trace HDA and audio timers to qemu.log")
    args = parser.parse_args()
    if args.relaunch and not args.full_track:
        parser.error("--relaunch requires --full-track")
    work = Path(tempfile.mkdtemp(prefix="xj380-audio-gui-"))
    print("Audio GUI QEMU workspace:", work, flush=True)
    run(["cp", "--reflink=auto", "--sparse=always", "--", args.image.resolve(strict=True), work / "system.img"])
    image = str(work / "system.img") + "@@1048576"

    def copy(source, destination):
        run(["mcopy", "-o", "-i", image, source, destination])

    for source, destination in (("out/kernel.krl", "system/kernel.krl"),
                                ("out/audio-demo.elf", "apps/audio-demo/audio-demo.elf"),
                                ("out/graphics.sys", "system/mod/graphics.sys"),
                                ("resources/星星点灯.mp3", "xaudio-test.mp3")):
        copy(ROOT / source, "::/" + destination)
    if args.relaunch:
        probe = work / "audio-probe.wav"
        with wave.open(str(probe), "wb") as output:
            output.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
            output.writeframes(b"".join(struct.pack("<hh", *([1000 if frame // 55 & 1 else -1000] * 2))
                                        for frame in range(48000)))
        copy(probe, "::/audio-probe.wav")

    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7), 0, 0, 0, password.encode())

    registry = work / "usereg.dat"
    registry.write_bytes(struct.pack("<i4x", 2) + account("Root", 0, "") +
                         account("audioprobe", 2, "launch123") + bytes(168 * 126))
    copy(registry, "::/system/config/usereg.dat")
    settings = work / "settings.json"
    run(["mcopy", "-i", image, "::/settings.json", settings])
    preferences = json.loads(settings.read_text())
    preferences["input_method"]["mode"] = "en"
    settings.write_text(json.dumps(preferences, ensure_ascii=False, indent=2) + "\n")
    copy(settings, "::/settings.json")
    # Use the production command so a default audio setting cannot silently
    # differ from run/justrun. Only isolate the image, display, debugger and
    # monitor; this environment has TCG rather than /dev/kvm.
    overrides = {"SUDO": "0", "DEBUG": "0", "KVM": "0", "SMP": "4", "DISPLAY_BACKEND": "none",
                 "VDISK_IMAGE": str(work / "system.img")}
    if args.backend is not None:
        overrides["AUDIO_BACKEND"] = args.backend
    if args.codec is not None:
        overrides["HDA_CODEC"] = args.codec
    with mock.patch.dict(os.environ, overrides):
        command = shlex.split(qemu_cmd())
    command[command.index("-monitor") + 1] = f"unix:{work}/hmp.sock,server=on,wait=off"
    command[command.index("-serial") + 1] = "file:" + str(work / "serial.log")
    command[command.index("-netdev") + 1] = "user,id=net0"
    command.append("-no-reboot")
    backend = command[command.index("-audiodev") + 1]
    codec = next(value for value in command if value.startswith("hda-") and ",audiodev=" in value)
    if args.trace:
        command.extend(["-trace", "enable=hda_audio_*", "-trace", "enable=audio_timer_*"])
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    vm = StockVM(work)
    result = {"backend": backend, "memory_mib": 8192, "cpus": 4, "ordinary_login": True,
              "ordinary_visitor_launch": True, "full_track": args.full_track, "codec": codec,
              "sdl_audio_driver": os.environ.get("SDL_AUDIODRIVER", "auto"), "passed": False}
    if args.relaunch:
        result["relaunch"] = False

    def launch_demo(arguments="", label="run-dialog"):
        before = vm.serial()
        launches = before.count("Process Name: elfrun")
        vm.key("meta_l-r")
        vm.wait(lambda: vm.serial().count("Process Name: elfrun") > launches, 30, label)
        time.sleep(3)
        # The ordinary window manager cascades successive run dialogs.
        offset = 32 * launches
        vm.click(300 + offset, 183 + offset)
        vm.key("ctrl-a")
        vm.key("backspace")
        vm.text("/apps/audio-demo/audio-demo.elf" + arguments)
        vm.click(400 + offset, 231 + offset)
        return len(before)

    def approve_file(label):
        time.sleep(1)
        raw = vm.screenshot(label)
        width, height, _ = read_ppm(raw)
        panel_width = 720 if width > 760 else width - 32
        vm.click((width - panel_width) // 2 + 100, (height - 420) // 2 + 383)

    try:
        with (work / "qemu.log").open("wb") as output:
            vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT,
                                          cwd=ROOT, env={**os.environ, "TMPDIR": str(work)})
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 40, "boot-menu")
            vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 90, "login")
            time.sleep(3)
            vm.screenshot("login")
            vm.text("launch123")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 60, "desktop")
            time.sleep(3)
            vm.screenshot("desktop")
            launch_demo()
            vm.wait(lambda: "XAudio: SKIP /xaudio-test.wav" in vm.serial(), 40, "pcm-and-file-consent")
            approve_file("file-consent")
            vm.wait(lambda: "XAudio: PASS player start" in vm.serial(), 30, "mp3-start")
            started = time.monotonic()
            while time.monotonic() - started < (1200 if args.full_track else args.seconds + 60):
                content = vm.healthy()
                assert "XAudio: FAIL" not in content and "audio: HDA loss" not in content, content[-8000:]
                assert "audio: DMA" not in content, content[-8000:]
                positions = [int(value) for value in re.findall(r"XAudio: playing (\d+) ms", content)]
                if args.full_track and "XAudio: ALL PASS" in content:
                    result["passed"] = True
                    break
                if not args.full_track and positions and positions[-1] >= args.seconds * 1000:
                    result["passed"] = True
                    break
                time.sleep(.1)
            result["last_reported_ms"] = positions[-1] if positions else 0
            vm.screenshot("playback-verified")
            assert result["passed"], "MP3 did not reach the required playback progress"
            if args.relaunch:
                result["passed"] = False
                exited = "Process audio-demo exit with code 0."
                vm.wait(lambda: exited in vm.serial(), 30, "first-demo-exit")
                second_start = launch_demo(" /audio-probe.wav", "relaunch-run-dialog")
                vm.wait(lambda: "XAudio: PASS close mono" in vm.serial()[second_start:],
                        40, "relaunch-pcm-and-file-consent")
                assert "XAudio: PASS player start" not in vm.serial()[second_start:], \
                    "The new Visitor process did not wait for WAV file consent"
                approve_file("relaunch-file-consent")

                def relaunch_complete():
                    content = vm.healthy()
                    assert "XAudio: FAIL" not in content and "audio: HDA loss" not in content, content[-8000:]
                    assert "audio: DMA" not in content, content[-8000:]
                    return content.count("XAudio: ALL PASS") == 2 and content.count(exited) == 2

                vm.wait(relaunch_complete, 90, "relaunch-completion")
                vm.screenshot("relaunch-verified")
                result["relaunch"] = True
                result["normal_demo_exits"] = vm.serial().count(exited)
                result["passed"] = True
            vm.monitor("quit")
            vm.process.wait(timeout=10)
    finally:
        if vm.process and vm.process.poll() is None:
            vm.process.kill()
            vm.process.wait(timeout=5)
        result["serial"] = str(work / "serial.log")
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        (work / "timeline.json").write_text(json.dumps(vm.timeline, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
