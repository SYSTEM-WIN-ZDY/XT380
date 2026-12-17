"""Exercise native font ABI, tamper rejection and ordinary GUI on disposable ext4 roots."""
import argparse
import hashlib
import importlib.util
import json
import mmap
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from run_native_ext4_qemu import ROOT, ninja_command, run
from run_busyterm_qemu import TerminalVM

sys.path.insert(0, str(ROOT))
from tools import ninja_build as build
from tools.build_guard import require_unlocked


def compile_probe(work):
    command = ninja_command("out/sigtest.elf.o")
    command[command.index("-c") + 1] = str(ROOT / "tests/font_api_runtime_probe.cpp")
    command[command.index("-o") + 1] = str(work / "probe.o")
    command[command.index("-MF") + 1] = str(work / "probe.d")
    run(*command, cwd=ROOT)
    command = ninja_command("out/sigtest.elf")
    command[command.index("out/sigtest.elf.o")] = str(work / "probe.o")
    command[command.index("-o") + 1] = str(work / "probe.elf")
    run(*command, cwd=ROOT)


def boot(image, output, run_id, gui=False):
    output.mkdir()
    vm = TerminalVM(output)
    command = ["qemu-system-x86_64", "-machine", "q35", "-cpu", "max", "-accel", "tcg", "-m", "2048",
               "-smp", "4", "-bios", str(ROOT / "OVMF.fd"), "-display", "none", "-monitor",
               f"unix:{output}/hmp.sock,server=on,wait=off", "-no-reboot", "-serial",
               "file:" + str(output / "serial.log"), "-nic", "none", "-drive",
               f"if=none,id=system,format=raw,file={image}", "-device", "ahci,id=ahci", "-device",
               "ide-hd,bus=ahci.0,drive=system,bootindex=0"]
    with image.open("rb") as backing, mmap.mmap(backing.fileno(), 0, access=mmap.ACCESS_READ) as disk, \
            (output / "qemu.log").open("wb") as log:
        def proof(label):
            return disk.find(f"FONT_PROOF {run_id} {label}".encode()) >= 0

        vm.process = subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=log,
                                      stderr=subprocess.STDOUT, env={**os.environ, "TMPDIR": str(output)})
        try:
            vm.wait(lambda: "XJ380 Boot Manager" in vm.serial(), 60, "boot-menu")
            if "Root Dir Open Success." not in vm.serial(): vm.key("ret")
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")
            if gui:
                time.sleep(3)
                vm.text("shell123")
                vm.key("ret")
                vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
                time.sleep(2)
                vm.screenshot("desktop")
                for count in range(1, 4):
                    vm.click(1175, 287, double=True)
                    vm.wait(lambda: vm.serial().count("Process Name: fmanager") >= count, 45,
                            "fmanager-" + str(count))
                    # A stock guest app asks for access to /. Exercise its real
                    # consent dialog before attempting another desktop gesture.
                    until = time.monotonic() + 3
                    while time.monotonic() < until:
                        if vm.approve_permission(): break
                        time.sleep(.2)
                vm.screenshot("three-applications")
                vm.click(335, 10)
                vm.wait(lambda: "Process Name: ctrlmenu" in vm.serial(), 45, "control-center")
                time.sleep(2)
                vm.screenshot("control-center")
            else:
                vm.wait(lambda: proof("SNAPSHOT"), 180, "font-draw")
                vm.screenshot("fonts")
                vm.wait(lambda: proof("DONE_"), 180, "font-tests")
                assert proof("DONE_PASS 0\n"), vm.serial()[-8000:]
                prefix = f"FONT_PROOF {run_id} ".encode()
                position, records = 0, []
                while (position := disk.find(prefix, position)) >= 0:
                    end = disk.find(b"\n", position)
                    record = disk[position:end + 1].decode()
                    if record not in records: records.append(record)
                    position = end + 1
                (output / "proof.txt").write_text("".join(records))
                vm.screenshot("complete")
            vm.healthy()
        finally:
            if vm.process.poll() is None:
                vm.monitor("quit")
                vm.process.wait(timeout=15)
        assert vm.process.returncode == 0
    return {"status": "PASS", "qemu_exit": vm.process.returncode,
            "serial_pass_records": vm.serial().count("TEXT_RUNTIME PASS"), "run_id": run_id, "gui": gui}


def main():
    require_unlocked(ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    parser.add_argument("--cases", nargs="+", choices=("fonts", "tampered", "gui"),
                        default=["fonts", "tampered", "gui"])
    args = parser.parse_args()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    result = {"status": "RUNNING", "cases": {}, "artifacts": {}}
    for name in ("out/kernel.krl", "out/graphics.sys", "out/libxapi.so.1", "font/ttf/XJ380L.ttf", "font/ttf/XJ380B.ttf"):
        result["artifacts"][name] = hashlib.sha256((ROOT / name).read_bytes()).hexdigest()
    try:
        with tempfile.TemporaryDirectory(prefix="xj380-font-runtime-") as temporary:
            work = Path(temporary)
            compile_probe(work)
            stage = work / "root"
            build.stage_full_system(stage, include_linux_compat=False)
            spec = importlib.util.spec_from_file_location("font_images", ROOT / "OpenXJ380/tools/make_disk_image.py")
            images = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(images)
            for case in args.cases:
                run_id = uuid.uuid4().hex
                shutil.copy2(ROOT / "out/login.elf" if case == "gui" else work / "probe.elf",
                             stage / "apps/system/login/login.elf")
                shutil.copy2(ROOT / "font/ttf/XJ380B.ttf", stage / "system/resources/font/XJ380B.ttf")
                env = stage / "system/system.env"
                env.write_bytes((ROOT / "resources/environment/system.env").read_bytes() +
                                (b"\nFONT_API_TAMPER=1\n" if case == "tampered" else b"\n") +
                                f"FONT_API_RUN_ID={run_id}\n".encode())
                if case == "tampered":
                    with (stage / "system/resources/font/XJ380B.ttf").open("r+b") as font:
                        font.seek(256)
                        byte = font.read(1)
                        font.seek(256)
                        font.write(bytes([byte[0] ^ 1]))
                if case == "gui":
                    home = stage / "users/fontprobe"
                    (home / "desktop").mkdir(parents=True, exist_ok=True)
                    shutil.copy2(ROOT / "out/fmanager.elf", home / "desktop/fmanager.elf")
                    (home / "desktop_icons.dat").write_bytes(
                        struct.pack("<III256si", 0x49434f4e, 1, 1, b"fmanager.elf", 62))
                    def account(name, kind, password):
                        return struct.pack("<64si7?5xQQi64s4x", name.encode(), kind, *([True] * 7),
                                           0, 0, 0, password.encode())
                    (stage / "system/config/usereg.dat").write_bytes(
                        struct.pack("<i4x", 2) + account("Root", 0, "") + account("fontprobe", 2, "shell123") +
                        bytes(168 * 126))
                    (stage / "settings.json").write_text(json.dumps({"input_method": {"mode": "en"}}))
                image = work / (case + ".img")
                images.build_image(stage, image, filesystem="ext4")
                result["cases"][case] = boot(image, evidence / case, run_id, gui=case == "gui")
                image.unlink()
                (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
        result["status"] = "PASS"
    finally:
        if result["status"] != "PASS": result["status"] = "FAIL"
        (evidence / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2), flush=True)


if __name__ == "__main__":
    main()
