"""Verify audio recovery and actual MP3 playback on a disposable FAT image.

Requires ninja all, XJ380.img, QEMU and mtools. The fault wrapper is linked only
into a temporary kernel; the probe replaces login only in a fresh image clone.
"""
import argparse
import json
import math
import os
from pathlib import Path
import shlex
import struct
import subprocess
import sys
import tempfile
import time
import wave

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from tools.ninja_build import SDL_AUDIO_BACKEND, qemu_cmd
from audio_capture_check import check_capture


def run(command):
    subprocess.run([str(value) for value in command], cwd=ROOT, check=True)


def ninja_command(target):
    output = subprocess.check_output(["./ninja", "-f", "build.ninja", "-t", "commands", target],
                                     cwd=ROOT, text=True)
    return shlex.split(output.strip().splitlines()[-1].rsplit(" && ", 1)[-1])


def compile_source(target, source, output, extra=()):
    command = ninja_command(target)
    command[command.index("-c") + 1] = str(source)
    command[command.index("-o") + 1] = str(output)
    command[command.index("-MF") + 1] = str(output) + ".d"
    run(command + list(extra))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, default=ROOT / "XJ380.img")
    parser.add_argument("--timeout", type=float, default=180)
    parser.add_argument("--backend", choices=("wav", "sdl", "pa", "none"), default="wav")
    parser.add_argument("--memory", type=int, default=2048)
    parser.add_argument("--mp3-seconds", type=int, default=1)
    parser.add_argument("--no-fault", action="store_true", help="exercise normal playback without fault injection")
    parser.add_argument("--device", choices=("hda", "sb16", "ac97"), default="hda")
    parser.add_argument("--device-only", action="store_true", help="prepare the disposable disk without starting QEMU")
    parser.add_argument("--codec", help="Override the project's HDA_CODEC setting")
    parser.add_argument("--audio-source", type=Path,
                        help="optional previous kernel/audio/audio.cpp for reproducing the regression")
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    work = Path(tempfile.mkdtemp(prefix="xj380-audio-qemu-"))
    print("Audio QEMU workspace:", work, flush=True)
    compile_source("out/audio-demo.elf.o", ROOT / "user/audio_demo.cpp", work / "demo.o",
                   ["-Dmain=audio_demo_main"])
    extra = ["-DAUDIO_RUNTIME_MP3_SECONDS=" + str(args.mp3_seconds)]
    if args.no_fault:
        extra.append("-DAUDIO_RUNTIME_NO_FAULT")
    compile_source("out/audio-demo.elf.o", ROOT / "tests/audio_runtime_probe.cpp", work / "probe.o", extra)
    command = ninja_command("out/audio-demo.elf")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    command[command.index("out/audio-demo.elf.o")] = str(work / "demo.o")
    run(command + [str(work / "probe.o")])
    compile_source("out/special/main.o", ROOT / "tests/audio_dma_fault_probe.cpp", work / "fault.o")
    command = ninja_command("out/kernel.krl")
    command[command.index("-o") + 1] = str(work / "kernel.krl")
    if args.audio_source:
        compile_source("out/kernel/audio/audio.o", args.audio_source.resolve(strict=True), work / "old-audio.o",
                       ["-I" + str(ROOT / "kernel/audio")])
        command[command.index("out/kernel/audio/audio.o")] = str(work / "old-audio.o")
    if not args.no_fault:
        command += ["--wrap=_Z13audio_backendv", str(work / "fault.o")]
    run(command)
    disk = work / "system.img"
    run(["cp", "--reflink=auto", "--sparse=always", "--", image, disk])
    with wave.open(str(work / "tone.wav"), "wb") as out:
        out.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
        out.writeframes(b"".join(struct.pack("<hh", int(5000 * math.sin(i * .07)),
                                             int(5000 * math.sin(i * .07))) for i in range(48000)))
    for source, destination in ((work / "kernel.krl", "::/system/kernel.krl"),
                                (work / "probe.elf", "::/apps/system/login/login.elf"),
                                (work / "tone.wav", "::/audio-probe.wav"),
                                (ROOT / "resources/星星点灯.mp3", "::/xaudio-test.mp3")):
        run(["mcopy", "-o", "-i", str(disk) + "@@1048576", source, destination])
    run(["mcopy", "-o", "-i", str(disk) + "@@1048576",
         ROOT / "OpenXJ380/resources/licenses/es1371.txt", "::/system/licenses/es1371.txt"])
    for module in sorted((ROOT / "out").glob("*.sys")):
        run(["mcopy", "-o", "-i", str(disk) + "@@1048576", module, "::/system/mod/" + module.name])
    serial = work / "serial.log"
    # The CLI explicitly chooses a backend. In particular WAV/none regression
    # tests must not depend on discovering a working desktop audio service.
    defaults = shlex.split(qemu_cmd(audio_backend=SDL_AUDIO_BACKEND if args.backend == "sdl" else args.backend))
    backend = defaults[defaults.index("-audiodev") + 1] if args.backend == "sdl" else args.backend + ",id=snd0"
    codec = "hda-output,use-timer=off,audiodev=snd0"
    codec = next((value for value in defaults if value.startswith("hda-") and ",audiodev=" in value), codec)
    if args.codec is not None:
        codec = args.codec + ",audiodev=snd0"
    if args.backend == "wav":
        backend += ",path=" + str(work / "capture.wav")
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-m", str(args.memory), "-smp", "4",
               "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor", "stdio", "-no-reboot",
               "-serial", "file:" + str(serial), "-nic", "user,model=e1000",
               "-drive", f"if=none,id=system,format=raw,file={disk},cache=writeback",
               "-device", "ahci,id=ahci", "-device", "ide-hd,bus=ahci.0,drive=system,bootindex=0",
               "-audiodev", backend,
               "-device", "ich9-intel-hda", "-device", codec]
    if args.device != "hda":
        command = command[:-4] + ["-device", ("sb16" if args.device == "sb16" else "AC97") + ",audiodev=snd0"]
    (work / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    if args.device_only:
        print("Prepared disk:", disk, flush=True)
        return
    content = ""
    with (work / "qemu.log").open("w") as log:
        process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.PIPE, stdout=log, stderr=log,
                                   text=True, env={**os.environ, "TMPDIR": str(work)})
        started = time.monotonic()
        entered = False
        try:
            while process.poll() is None and time.monotonic() - started < args.timeout:
                content = serial.read_text(errors="replace") if serial.exists() else ""
                if not entered and time.monotonic() - started > 8:
                    process.stdin.write("sendkey ret\n")
                    process.stdin.flush()
                    entered = True
                if "AUDIO_RUNTIME COMPLETE failures=0\n" in content or "AUDIO_RUNTIME COMPLETE failures=1\n" in content:
                    break
                time.sleep(.1)
            if process.poll() is None:
                process.stdin.write("quit\n")
                process.stdin.flush()
                process.wait(timeout=10)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    print("\n".join(line for line in content.splitlines()
                    if "audio:" in line or "XAudio:" in line or "AUDIO_RUNTIME" in line), flush=True)
    result = {"serial": str(serial), "device": args.device, "backend": backend, "codec": codec if args.device == "hda" else None, "mp3_seconds": args.mp3_seconds,
              "fault_injection": not args.no_fault, "stopped_via_host_quit": True,
              "clean_guest_shutdown_claim": False}
    result["passed"] = "AUDIO_RUNTIME COMPLETE failures=0" in content
    if not args.no_fault:
        result["passed"] &= "AUDIO_RUNTIME injected DMA loss" in content
    else:
        result["passed"] &= "audio: DMA" not in content and "audio: HDA loss" not in content
    if args.backend == "wav":
        result["capture"] = check_capture(work / "capture.wav")
        result["passed"] &= result["capture"]["passed"]
    result["passed"] &= "Page fault virtual address (cr2)" not in content
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
